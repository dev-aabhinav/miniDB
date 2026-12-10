# miniDB

A small relational database built from scratch in C++17, with a live web dashboard that shows its
internals: pages moving through the buffer pool, B+ tree splits, the write-ahead log, crash recovery.

> **Status: complete (11 milestones).** Engine, SQL, HTTP API, dashboard, performance work and deployment
> pipeline are built and tested. Live demo: not deployed yet: the cloud accounts are the owner's to create, and every
> step is in [docs/DEPLOYMENT.md](docs/DEPLOYMENT.md).

**Highlights**
- **Crash-safe:** write-ahead log, ARIES-style recovery, and thousands of randomized `kill -9` and simulated power-loss
  runs checked exactly after every recovery (including four threads and tables with indexes).
- **Concurrent and isolated:** page latches with B+ tree latch crabbing, strict two-phase locking with deadlock detection,
  three isolation levels.
- **SQL with a cost-based planner** whose choices were checked against measured timings (and corrected once by them).
- **Fast where it matters:** ~70,000 SQL point lookups per second with 4 threads, p99 under 0.2 ms; read-only
  transactions never touch the log; the log truncates itself at quiet checkpoints.
- **Watchable:** a dashboard shows the B+ tree splitting live, the buffer pool, the log, a real crash and recovery, and a
  load test with latency percentiles.
- **Honest numbers:** every figure comes from a saved run ([docs/BENCHMARKS.md](docs/BENCHMARKS.md)); every design choice
  is an ADR with the alternatives and the measured consequences.

## Features

| Area | Status |
|---|---|
| 4 KB pages, DiskManager (`pread`/`pwrite`/`fsync`) | done |
| Buffer pool with pin counts, dirty pages, LRU and LRU-2 replacement | done |
| Disk-backed B+ tree (search, insert/split, delete/merge, range scans) | done |
| Extendible hash index | done |
| Write-ahead log, checkpoints, ARIES-style crash recovery (analysis, redo, undo, CLRs) | done |
| Transactions: begin / commit (fsync) / abort (rollback) | done |
| Thread-safe buffer pool, page latches, B+ tree latch crabbing (optimistic + pessimistic) | done (does not scale yet: see benchmarks) |
| Strict 2PL lock manager (IS/IX/S/X, FIFO, upgrades), deadlock detection, 3 isolation levels | done |
| Tables: INTEGER / VARCHAR(n) / NULL, rows in slotted pages, logged with rollback by row id | done |
| Catalog in system tables (page 0), CREATE TABLE / CREATE INDEX | done |
| Secondary indexes on any columns (composite, UNIQUE), index scans with prefix ranges | done |
| SQL: CREATE TABLE / INDEX, INSERT, SELECT (WHERE, two-table JOIN, ORDER BY, LIMIT, COUNT(*)), UPDATE, DELETE, BEGIN / COMMIT / ROLLBACK, ANALYZE | done |
| Cost-based planner with statistics; `EXPLAIN` and `EXPLAIN ANALYZE` | done |
| HTTP API ([docs/API.md](docs/API.md)): per-visitor sessions and scratch tables, rate and size limits | done |
| Live event stream (Server-Sent Events), tree / buffer pool / log views, metrics | done |
| Crash lab: SIGKILL a worker process mid-transaction, recover, verify | done |
| Web dashboard: query console, live B+ tree with search animation, buffer pool & log, crash lab, load test ([web/](web/README.md)) | done |
| Read-only transactions without log records or fsync; log truncation at quiet checkpoints; periodic checkpoints | done |
| Deployment: Docker image (amd64 + arm64), Caddy (HTTPS), CI build / smoke test / deploy with rollback, backups ([deploy/](deploy/README.md)) | done (not yet run on the cloud VM) |

## Quick start (local)

Requirements: a C++17 compiler (GCC 11+ or Clang 14+), CMake 3.16+, Ninja (optional).
GoogleTest is used from the system if installed, otherwise downloaded at configure time.

```bash
git clone https://github.com/dev-aabhinav/miniDB && cd miniDB
cmake -B build -G Ninja
cmake --build build
ctest --test-dir build
```

Sanitizer builds:

```bash
cmake -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DENABLE_SANITIZERS=ON -DMINIDB_BUILD_BENCH=OFF && cmake --build build-asan && ctest --test-dir build-asan
cmake -B build-tsan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DENABLE_TSAN=ON -DMINIDB_BUILD_BENCH=OFF && cmake --build build-tsan && ctest --test-dir build-tsan
```

Long crash test (forks and kills a child 200 times, verifies every recovery):

```bash
./build/crash_test 200 0 1 25000 4   # 200 kills, power loss off (1 = on), seed 1, max delay us, 4 threads
```

SQL shell:

```bash
./build/minidb_sql mydb
```
```sql
CREATE TABLE users (id INTEGER NOT NULL, name VARCHAR(20), age INTEGER);
CREATE UNIQUE INDEX users_id ON users (id);
INSERT INTO users VALUES (1, 'ann', 31), (2, 'bo', 25);
EXPLAIN ANALYZE SELECT name FROM users WHERE id = 2;
```

API server (creates the shared demo tables on first start; see [docs/API.md](docs/API.md)):

```bash
./build/minidb_server --data data --port 8080
curl -s -X POST localhost:8080/api/session                     # -> {"token": "..."}
curl -s -X POST -H "X-Visitor-Token: <token>" --data "SELECT COUNT(*) FROM orders" localhost:8080/api/query
curl -s -N localhost:8080/api/events                             # live events, 4 messages a second
```

Note: the first start takes about 6-7 s. The log peaks at about 385 MB while the demo tables are built and is
truncated to a few bytes afterwards ([measured](bench/results/m9_readonly_and_truncation_2026-12-09.md)).

Dashboard (with the server above running):

```bash
cd web && npm ci && npm run dev     # http://localhost:5173
```

Docker (the production image; [deploy/](deploy/README.md) has the full stack with HTTPS):

```bash
docker build -f deploy/Dockerfile -t minidb .
docker run -d -p 8080:8080 -v minidb-data:/data -e MINIDB_ALLOWED_ORIGIN=http://localhost:5173 minidb
```

## Architecture

```mermaid
flowchart TD
    WEB["Web dashboard"] --> API["HTTP API + SSE"] --> SQL["SQL layer"] --> TBL["Tables + catalog"]
    TBL --> TXN["Transactions / locks"] --> IDX["B+ tree / hash index"] --> BPM["Buffer pool"] --> DM["Disk manager"]
    BPM --> WAL["Write-ahead log"]
```

## Documentation

| Document | What it covers |
|---|---|
| [docs/SYSTEM_DESIGN.md](docs/SYSTEM_DESIGN.md) | The whole system on one page: goals, architecture, capacity, failure modes, scaling limits |
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | Every component, data flows, threading and lock order, on-disk formats |
| [docs/adr/](docs/adr/) | 38 architecture decision records |
| [docs/API.md](docs/API.md) | The HTTP API, with real captured responses |
| [docs/BENCHMARKS.md](docs/BENCHMARKS.md) | Every measurement, how to reproduce it, and what is not measured |
| [docs/DEPLOYMENT.md](docs/DEPLOYMENT.md) | Running it on Oracle Cloud and Vercel, costs and risks |
| [docs/RUNBOOK.md](docs/RUNBOOK.md) | Operating it: health, deploys, rollback, backups, incidents |

## Benchmarks

All numbers below were measured on a **shared 4-vCPU cloud VM**, not a dedicated machine; raw output,
commands and machine specs are in [`bench/results/`](bench/results/), indexed in
[docs/BENCHMARKS.md](docs/BENCHMARKS.md) (with what has not been measured).

**The whole system** ([`m9_readonly_and_truncation_2026-12-09.md`](bench/results/m9_readonly_and_truncation_2026-12-09.md), fsync on)

| Measurement | Result |
|---|---|
| SQL point lookups, 4 threads, through the server's engine (3 runs of 5 s) | 67,995 - 76,805 / s; p50 45-51 µs; p99 154-180 µs (before M9: 9,704 - 11,909 / s, p99 1.4-2.7 ms) |
| Log writes per read-only SELECT | none (before M9: an fsync and two records) |
| Log size after the first start / peak during it | 76 bytes / ~385 MB (before M9: 1.59 GB / 1.59 GB) |

**Crash recovery** ([`recovery_2026-12-08.md`](bench/results/recovery_2026-12-08.md),
[`crash_test_2026-12-08.md`](bench/results/crash_test_2026-12-08.md))

| Measurement | Result |
|---|---|
| Random `kill -9` crashes, every recovery checked for exact committed data + valid B+ tree | 1,000 / 1,000 passed |
| Same, plus a simulated power loss (random cut of the unsynced log tail) | 1,000 / 1,000 passed |
| Random `kill -9` with 4 threads writing concurrently (exact per-thread check) | 1,000 / 1,000 passed in M3, but M5 stress testing then found two rare recovery bugs in this scenario (1 to 2 runs in 100 of the test under parallel stress; fixed, with regression tests). After the fixes: 1,000 / 1,000 again ([results](bench/results/crash_test_threads_m5_2026-12-09.md)) |
| Same with 4 threads + simulated power loss | after the fixes: 1,000 / 1,000 |
| All eight crash tests, 240 runs each, 6 processes in parallel (after the fixes) | 1,920 / 1,920 passed |
| Tables with a UNIQUE and a composite index, 4 threads, random `kill -9`: row count, sum and every index exact | 300 / 300, and 300 / 300 with power loss ([results](bench/results/table_crash_test_2026-12-09.md)) |
| Bank transfers in locked transactions (4 threads) + random `kill -9`: total exact after every recovery | 300 / 300, and 300 / 300 with power loss ([results](bench/results/bank_crash_test_2026-12-09.md)) |
| Crash lab (M7): SQL bank transfers, worker process `kill -9`ed, recovered in a new process | 200 / 200 verified, recovery median 12.1 ms ([results](bench/results/crashlab_runs_2026-12-09.md)) |
| Recovery time in those runs (median / p99) | 1.15 ms / 3.20 ms (kill only) |
| Recovery time, 8.0 MB of log after the checkpoint, nothing flushed, 1,000-op loser | 67.8 ms |
| Recovery time, 71.0 MB of log after the checkpoint, same setup | 388.0 ms |
| Log volume per random B+ tree insert (byte-range page logging) | 7,170 bytes |

**Concurrency** ([`concurrency_2026-12-09.md`](bench/results/concurrency_2026-12-09.md), B+ tree in memory, no logging)

| Measurement | Result |
|---|---|
| B+ tree ops/sec, 1 thread (read-heavy / mixed / write-heavy, optimistic) | 1.89M / 1.62M / 1.76M |
| Same with 4 threads | 412k / 318k / 263k (slower: see next row) |
| Buffer pool alone, page accesses/sec, 1 -> 2 threads | 22.6M -> 2.25M (single pool mutex) |
| Optimistic vs pessimistic latch crabbing at 4 threads | 1.9x / 3.8x / 2.4x faster |

**Tables and indexes** ([`table_2026-12-09.md`](bench/results/table_2026-12-09.md), 100,000 rows, 1 thread, fsync off)

| Measurement | Result |
|---|---|
| Inserts/sec with 0 / 1 / 2 secondary indexes | 72k / 27k / 16k |
| Point lookup `WHERE id = k`: unique index vs full scan | 3.7 us vs 24.9 ms |
| Range query, index scan time / full scan time, at 1% / 10% / 30% / 100% of rows | 0.05x / 0.38x / 1.05x / 3.4x |
| B+ tree, 1 thread, after the byte-key change vs before (read-heavy / mixed / write-heavy) | -10% / -7% / -27% ([results](bench/results/tree_bytes_keys_2026-12-09.md)) |

**SQL** ([`sql_2026-12-09.md`](bench/results/sql_2026-12-09.md), 100,000 rows, 1 thread, fsync off)

| Measurement | Result |
|---|---|
| Planner's index-vs-scan choice within 10% of the faster measured path, selectivity 0.1% to 100% | 10 / 10 after recalibrating one constant (9 / 10 before; the benchmark caught it); in-sample, see the file |
| Join with a selective filter: index nested loop vs nested loop | 0.9 ms vs 737 ms |
| `SELECT * FROM users WHERE id = k` through SQL (parse, plan, execute, autocommit) | 6.8 us |
| Single-row INSERT statements (table with 2 indexes) | 16,000 / s |
| Random queries checked against a brute-force reference (differential tests, 40 seeds) | ~40,000, all equal |

Index-only results from the
original engine (before the page-LSN layout change) are kept in `bench/results/` with their dates.

## Repository map

```
engine/   storage engine library (include/minidb, src), unit tests, tools
bench/    benchmark programs and saved results (bench/results/)
server/   HTTP API server, visitors, crash-lab worker (M7)
web/      React dashboard (M8): src/, unit tests, e2e/ end-to-end tests
deploy/   Dockerfile, compose stack with Caddy, VM setup / deploy / backup scripts (M10)
docs/     SYSTEM_DESIGN, ARCHITECTURE, API, BENCHMARKS, DEPLOYMENT, RUNBOOK, ADRs
```

## Project history

<details>
<summary>What each milestone added</summary>

> The storage engine (pages, buffer pool with LRU and LRU-2, disk-backed B+ tree,
> extendible hashing) has a write-ahead log, transactions with commit/abort, checkpoints and ARIES-style
> crash recovery, is thread-safe (page latches, B+ tree latch crabbing), and isolates transactions with
> strict two-phase locking, deadlock detection and three isolation levels. M5 added tables: rows in
> slotted pages, a crash-safe catalog, and secondary indexes (unique or not) on any columns. Stress
> testing in M5 found and fixed two rare recovery bugs in the multi-threaded crash scenario (details
> in the benchmarks section). M6 added SQL: a hand-written parser, a cost-based planner (whose
> choices are checked against measured timings), Volcano executors, joins, transactions and EXPLAIN
> ANALYZE. M7 added an HTTP API: visitors get their own scratch tables next to shared read-only data,
> a live stream of engine events (splits, evictions, log flushes, commits, deadlocks), views of the B+ tree,
> buffer pool and log, and a crash lab that SIGKILLs a worker process mid-transaction and verifies the
> recovery. M8 added the web dashboard: a query console, the B+ tree drawn live with an animated search,
> the buffer pool and log, the crash lab, and a load test with latency percentiles. M9 stopped read-only
> transactions from writing to the log (reads went from ~11,000 to ~70,000 per second, p99 from ~2 ms to
> ~0.17 ms) and made the log shrink at checkpoints (1.59 GB after setup -> 76 bytes). M10 made it deployable: a
> Docker image (amd64 and arm64), Caddy for HTTPS, an automatic build-test-deploy pipeline with rollback, for an
> Oracle Cloud Always Free VM and Vercel ([docs/DEPLOYMENT.md](docs/DEPLOYMENT.md)).
> M11: system design document, final documentation pass.

</details>

## License

MIT, see [LICENSE](LICENSE).
