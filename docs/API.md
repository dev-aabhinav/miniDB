# HTTP API

`minidb_server` serves the database over HTTP (M7). The dashboard (M8) is its only planned client, but
any HTTP client works. Every example response below was captured from a real server on 2026-12-09
(`./build/minidb_server --port 18080` with fresh shared data). Long arrays are shortened with `…`.

- Base URL: `http://<host>:8080` (default port; see [Running](#running-the-server)).
- Responses are JSON (`application/json`) except `/api/events` (Server-Sent Events).
- INTEGER values in query results beyond ±2^53 are sent as strings, because JavaScript numbers lose
  precision above that. (Counters are plain numbers: they stay far below 2^53.)
- Errors always look like `{"error": "message"}` with a 4xx or 5xx status, **except SQL errors**,
  which are part of a normal `200` query result (`"ok": false`). See [Errors](#errors).

## Visitors and tokens

Anyone who opens the dashboard is a *visitor* (ADR 0032). A visitor gets:
- **read-only access to the shared tables** `users` (10,000 rows), `orders` (50,000) and `products`;
- **their own namespace** for scratch tables: up to 5 tables of 10,000 rows each. Other visitors
  cannot see them. They are dropped 30 minutes after the visitor's last request, or when the server restarts;
- **one SQL session**, so `BEGIN … COMMIT` spans requests. A transaction left open for 60 s is rolled back.

Send the token in the `X-Visitor-Token` header. Endpoints marked *token* return 401 without a valid token.

### `POST /api/session`
Creates a visitor. No body. **201**:
```json
{"token":"fa05e728c0a0175446e6831c29d610e9","limits":{"max_tables":5,"max_rows_per_table":10000,
 "max_result_rows":1000,"statement_timeout_ms":2000,"requests_per_second":10.000,"idle_timeout_s":1800}}
```
429 if the client IP created 10 sessions in the last minute, or if 200 visitors are already active.

## Queries

### `POST /api/query` (*token*)
The body is one SQL statement as plain text (at most 16 KB). The SQL dialect is listed in the [README](../README.md) (M6).
**200** whether the statement worked or not:
```json
{"ok":true,"message":"SELECT 2","columns":["id","name","age"],"rows":[[196,"Laitash",30],[372,"Yarain",30]],
 "truncated":false,"plan":"","affected":2,"elapsed_ms":0.518,"in_transaction":false}
```
| Field | Meaning |
|---|---|
| `ok` | false: the statement failed; see `error`. Inside a transaction, the whole transaction was rolled back (ADR 0031). |
| `error` | `{"message", "line", "column"}`; `line`/`column` only for syntax errors |
| `message` | PostgreSQL-style tag: `SELECT 2`, `INSERT 2`, `UPDATE 1`, `CREATE TABLE`, `BEGIN` … |
| `columns`, `rows` | The result. NULL is `null`. At most 1,000 rows; `truncated` says more existed |
| `plan` | The plan text, for `EXPLAIN` and `EXPLAIN ANALYZE` |
| `affected` | Rows returned, inserted, updated or deleted |
| `elapsed_ms` | Time inside the engine (parse, plan, execute) |
| `in_transaction` | Whether the visitor's session is now inside `BEGIN` |

Examples of failures, all with status 200:
```json
{"ok":false,"error":{"message":"table 'users' is shared and read-only: CREATE TABLE your own to write"}, …}
{"ok":false,"error":{"message":"expected a statement (SELECT, INSERT, UPDATE, DELETE, CREATE, DROP, BEGIN, COMMIT, ROLLBACK, ANALYZE, EXPLAIN), found 'selec' at line 1, column 1","line":1,"column":1}, …}
```
`EXPLAIN SELECT name FROM users WHERE city = 'Pune' AND age = 30` returns:
```
Project name  (est. rows=19 cost=6.4)
  -> IndexScan users_city_age on users  key: city = 'Pune' AND age = 30  (est. rows=19 cost=6.4)
```
Statements stop after 2 s (`statement timeout`). 409 if the same visitor already has a query running.

## Looking inside the engine

These need no token. With a token, `/api/tables` and `/api/tree` also include the visitor's own tables.

### `GET /api/tables`
```json
{"tables":[{"name":"users","shared":true,"rows":10000,
  "columns":[{"name":"id","type":"INTEGER","nullable":false},{"name":"name","type":"VARCHAR(20)","nullable":false}, …],
  "indexes":[{"name":"users_id","columns":"id","unique":true},{"name":"users_city_age","columns":"city, age","unique":false}]}, …]}
```
`rows` comes from the planner's statistics (exact after `ANALYZE`, re-analyzed after 20% change).

### `GET /api/tree?index=NAME[&max_nodes=N]`
The B+ tree's nodes, breadth-first from the root, at most `max_nodes` (default 200, at most 1000).
Keys are decoded to their column values (the RID suffix of non-unique indexes is dropped).
```json
{"index":"users_id","columns":"id","key_size":17,"leaf_max":162,"internal_max":193,
 "nodes":[{"page":703,"level":0,"kind":"internal","keys":["83","165","247", …],"children":[ … ]},
          {"page":…,"level":1,"kind":"leaf","keys":[ … ],"next":…}, …],
 "truncated":true,"height":2}
```
404 for an unknown index or another visitor's index; 400 if `max_nodes` is not a non-negative integer.
Pages are read one at a time under their latch, so while writers run the picture can be momentarily
inconsistent between two nodes (fine for a display).

### `GET /api/tree/path?index=NAME&key=VALUES`
The pages a lookup of `key` visits, root first, leaf last (the dashboard animates them). `key` is 1 to n
comma-separated values for the index's first columns; fewer values than columns search for the first key
with that prefix. `found`: the key at `leaf_index` in the last page starts with those values.
```json
{"index":"users_id","key":"42","pages":[703,701],"leaf_index":41,"found":true}
{"index":"users_city_age","key":"(pune, 30)","pages":[946,945,933],"leaf_index":22,"found":true}
```
400 for a value of the wrong type (`{"error":"'abc' is not an integer (column id)"}`), too long for its VARCHAR,
or too many / no values; 404 for an unknown or invisible index.

### `GET /api/bufferpool`
Every frame as `[frame, page, pin_count, dirty, kind]` (kind: `empty`, `db header`, `leaf`,
`internal`, `heap`, `other`, or `busy` for a page being written at that instant), plus counters.
```json
{"frames_total":1024,"hits":847273,"misses":3039,"evictions":4746,
 "frames":[[0,2045,0,false,"leaf"],[1,2053,0,false,"leaf"], …]}
```

### `GET /api/wal[?limit=N]`
The last log records (default 50, at most 64), described.
```json
{"durable_end":1589389864,"records":[
  {"lsn":1589389944,"type":"BEGIN","txn":135,"size":40,"durable":false,"text":"LSN 1589389944 txn 135 BEGIN"},
  {"lsn":1589389984,"type":"ABORT","txn":135,"size":40,"durable":false,"text":"LSN 1589389984 txn 135 ABORT"}]}
```
`durable` means the record is on disk (below `durable_end`, the fsynced end of the log).

### `GET /api/metrics`
All counters. `events` counts every event since start, by type.
```json
{"uptime_s":15.097,
 "pool":{"frames":1024,"hits":847273,"misses":3039,"evictions":4746,"pages_written":3219,"wal_forced_flushes":488},
 "log":{"records":465852,"bytes":1589390008,"fsyncs":623,"durable_end":1589389864},
 "locks":{"waits":0,"deadlocks":0,"waiting_now":0},
 "events":{"evict":4746,"page_write":3219,"split":2009,"merge":0,"new_root":10,"root_collapse":0,"log_flush":623,
           "checkpoint":2,"commit":133,"abort":2,"lock_wait":0,"deadlock":0,"query":7,"crash_lab":0},
 "visitors":1,"event_streams":0}
```

### `GET /api/health`
`{"status":"ok","visitors":0}`. For the host's health check.

## Live events: `GET /api/events[?since=SEQ]`

Server-Sent Events (ADR 0005). Every 250 ms the server sends one `tick` message containing the
engine events since the last tick (at most 200) and all counters:
```
event: tick
data: {"batch":{"seq":16,"missed":0,"events":[[15,1796835756012,"split",2736,2739,"leaf"],[16,1796835756012,"new_root",2740,0,""]]},"metrics":{…same as /api/metrics…}}
```
Each event is `[seq, time_ms, type, a, b, detail]`, `time_ms` in milliseconds since the Unix epoch:

| `type` | `a` | `b` | `detail` | Captured example |
|---|---|---|---|---|
| `split` | left page | new right page | `leaf` / `internal` | `[15,1796835756012,"split",2736,2739,"leaf"]` |
| `merge` | surviving page | removed page | `leaf` / `internal` | |
| `new_root` | new root page | | | `[16,1796835756012,"new_root",2740,0,""]` |
| `root_collapse` | new root page | | | |
| `evict` | evicted page | frame | | |
| `page_write` | page written to disk | | | |
| `log_flush` | durable end of the log (bytes) | | | `[9,1796835755968,"log_flush",1589488342,0,""]` |
| `checkpoint` | checkpoint LSN | | | |
| `commit` / `abort` | transaction id | | | `[10,1796835755968,"commit",144,0,""]` |
| `lock_wait` | waiting transaction | | the resource | |
| `deadlock` | victim transaction | | | |
| `query` | engine time in microseconds | 1 = ok, 0 = failed | statement kind | `[11,1796835755968,"query",676,1,"CREATE"]` |
| `crash_lab` | | | one line of the crash lab's log | |

- The server keeps the last 4,096 events. `missed` counts events that were dropped before this viewer
  read them (a burst larger than the buffer). Counters in `metrics` are always exact.
- To resume after a reconnect, pass the last `seq` you received as `since`. A `since` beyond the newest
  event (the server restarted, numbering began again) is treated as "from now".
- At most 32 streams are open at once (503 beyond that). Each one occupies a server thread (ADR 0004).

## Crash lab

A real crash test (ADR 0033). A separate worker process runs bank transfers (4 sessions, 20 accounts
of 1,000) on its own database, created fresh for each run. After a random 0.3–1.5 s it is killed with `SIGKILL`. A fresh process
then opens that database, which runs recovery, and checks that the total is still exactly 20,000. The
shared tables are never touched.

### `POST /api/crashlab/run` (*token*)
**202** `{"run":1}`. 409 if a run is in progress or the 10 s cooldown has not passed.
503 if this server has no crash lab (worker binary not found).

### `GET /api/crashlab`
The current or last run. Poll it (or watch for `crash_lab` events) until `phase` is `done` or `failed`.
```json
{"run":1,"phase":"done","committed_before_kill":76,"ran_ms":1375.108,"recovery_ms":15.249,"losers":3,
 "undo_logical":0,"undo_physical":0,"torn_tail":false,"total":20000,"verified":true,
 "runs_verified":1,"runs_failed":0,
 "log":["[    0.3 ms] run 1: starting a worker process (4 sessions doing bank transfers)",
        "[ 1436.0 ms] SIGKILL sent (killed); last report: 76 transfers committed",
        "[ 1456.9 ms] recovery: analysis: scanned 1753 records (2866168 bytes) from LSN 394 (checkpoint); 3 unfinished transaction(s) …",
        "[ 1456.9 ms] recovery: redo: re-applied 663 page change(s), skipped 0 already on disk",
        "[ 1456.9 ms] recovery: undo: txn 217 rolled back, ABORT written", …,
        "[ 1458.0 ms] verified: total = 20000 (exact), table and index consistent"]}
```
`phase` is one of `idle`, `starting`, `running`, `recovering`, `done`, `failed`.

## Load test

A 5 s workload inside the server's engine (ADR 0035): 4 threads, each with its own SQL session.
`read`: `SELECT name FROM users WHERE id = <random>`; `mixed`: the same plus 10% INSERTs into a private table,
at most 1,000 per run. Latency is timed around each statement (parse, plan, execute, commit; not HTTP).
Results of repeated runs: [bench/results/loadtest_2026-12-09.md](../bench/results/loadtest_2026-12-09.md).

### `POST /api/loadtest?workload=read|mixed` (*token*)
**202** `{"run":1}`. 409 `{"error":"a load test is already running"}` or while the 30 s cooldown lasts;
400 `{"error":"workload must be 'read' or 'mixed'"}`; 503 if the server has no load test.

### `GET /api/loadtest`
The current or last run. `series` has one entry per 250 ms window:
`[t_ms, ops_per_s, p50_us, p99_us, reads, writes]` (shortened to two windows here).
```json
{"run":1,"phase":"done","workload":"read","threads":4,"duration_ms":5000.387,
 "series":[[250.0,11076.0,126.0,1806.0,2769,0],[500.0,9696.0,151.0,2154.0,2424,0], …],
 "ops":53516,"writes":0,"errors":0,"ops_per_s":10702.371,"p50_us":163.0,"p99_us":2598.0,"max_us":21688.0,
 "pool_hits":214595,"pool_misses":120,"error":""}
```
`phase` is one of `idle`, `running`, `done`, `failed` (then `error` says why).

## Errors

| Status | When |
|---|---|
| 200 | Every query result, including SQL errors (`"ok": false`) |
| 201 / 202 | Session created / crash-lab or load-test run started |
| 204 | CORS preflight (`OPTIONS`) |
| 400 | Empty query body; a numeric parameter that is not a non-negative integer; a bad tree-path key; an unknown load-test workload |
| 401 | Missing, unknown or expired visitor token |
| 404 | Unknown endpoint or index |
| 409 | The visitor already has a query running; a crash-lab or load-test run is in progress or cooling down |
| 413 | Request body over 16 KB |
| 429 | Over the visitor's rate (10 requests/s, bursts of 20) or the per-IP session limit |
| 500 | A bug: the message says what was thrown |
| 503 | Too many event streams; no crash lab or load test on this server |

CORS: every response carries `Access-Control-Allow-Origin` set to the configured dashboard origin,
and allows the `X-Visitor-Token` and `Content-Type` headers.

## Running the server

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
./build/minidb_server --data data --port 8080 --origin http://localhost:5173
```

| Flag | Environment variable | Default | Meaning |
|---|---|---|---|
| `--data DIR` | `MINIDB_DATA_DIR` | `data` | Directory for `minidb.db`, `.wal`, `.master` and the crash lab's files |
| `--host HOST` | `MINIDB_HOST` | `0.0.0.0` | Address to listen on |
| `--port N` | `MINIDB_PORT` | `8080` | Port |
| `--origin URL` | `MINIDB_ALLOWED_ORIGIN` | `*` | The dashboard's origin, for CORS |
| `--behind-proxy` | `MINIDB_BEHIND_PROXY=1` | off | Take the client IP from the **last** `X-Forwarded-For` entry, the one the proxy appended (only behind exactly one trusted proxy; earlier entries are client-supplied) |

On first start the server creates the shared tables. `SIGTERM` or `SIGINT` stops it
cleanly with a checkpoint. After `SIGKILL` or a power cut the next start runs recovery.

**Startup and disk use ([measured](../bench/results/m9_readonly_and_truncation_2026-12-09.md)):** the first
start takes 6-7 s. Building the demo tables' indexes makes the log peak at about 385 MB (each page change is logged
as before and after byte ranges, ADR 0017); checkpoints then truncate it to a few bytes (ADR 0037), and a background
thread keeps checkpointing (every 8 MB of log). Later starts take ~0.06 s.
