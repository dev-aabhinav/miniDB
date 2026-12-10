# miniDB architecture

> **Version:** M11 (complete). Every component described here exists and is tested; milestone tags such as "(M5)"
> say when a part was added. The system-level view (requirements, limits, failure modes) is in
> [SYSTEM_DESIGN.md](SYSTEM_DESIGN.md).

## 1. The picture in one paragraph

Think of the database as a library. The **basement** (disk) stores everything in identical
**boxes** (4 KB pages). Librarians cannot read in the basement, so they bring boxes up to a
**reading desk** (the buffer pool) that only has room for a fixed number of boxes; when it is full,
one box goes back down (eviction). To find a book quickly they use the **catalog** (the B+ tree
index) instead of opening every box. Every change is first written in the **register** (the
write-ahead log) so it can be redone after a fire. Several **librarians** (threads) work at once and
must not tear the same page out of each other's hands (latches and locks). Visitors talk to the
**front desk** (the SQL layer), and the **glass wall** (the dashboard) lets anyone watch all of it.

## 2. Layers

```mermaid
flowchart TD
    WEB["Web dashboard (React, TypeScript, Vite)"] -->|HTTP JSON + SSE| API
    API["API server (cpp-httplib): visitors, SSE, crash lab"] --> SQL
    API -.->|"fork + exec, SIGKILL"| LAB["Crash-lab worker process (own database)"]
    SQL["SQL: lexer, parser, binder, cost-based planner, executors, sessions"] --> CAT
    CAT["Catalog, table heap (slotted pages), TableManager, secondary indexes"] --> TXN
    TXN["Transactions: strict 2PL lock manager + TransactionalTree"] --> IDX
    IDX["Indexes: B+ tree, extendible hash"] --> BPM
    CAT --> BPM
    TXN --> WAL
    BPM["Buffer pool manager + LRU / LRU-2 replacer"] --> DM
    BPM -->|"WAL rule: flush log before page"| WAL
    WAL["Write-ahead log + ARIES recovery"] --> LOGF[("log file + master record")]
    DM["DiskManager (pread / pwrite / fsync)"] --> DBF[("data file")]
```

Each layer only calls the layer below it. Upper layers never touch the disk directly: every page
goes through the buffer pool, which is what makes caching, the WAL rule and latching
enforceable in one place.

## 3. Components built so far

| Component | Files | Responsibility |
|---|---|---|
| Config | `engine/include/minidb/config.h` | `kPageSize = 4096`, `page_id_t`, `frame_id_t`, invalid-id sentinels. |
| DiskManager | `disk_manager.{h,cpp}` | One data file; page *p* lives at byte offset *p* x 4096. `ReadPage`, `WritePage` (looping `pread`/`pwrite` to handle short I/O), `AllocatePage`, `Sync` (`fsync`). Counts reads and writes. |
| Page | `page.h` | One in-memory frame: 4 KB buffer, page id, pin count, dirty flag. |
| Replacer | `replacer.h`, `lru_replacer.*`, `lru_k_replacer.*` | Chooses a victim among *unpinned* frames. LRU is O(1) (list + hash map). LRU-K (K=2) evicts the frame whose 2nd-most-recent access is oldest; resists sequential flooding; O(log n) with ordered sets. |
| BufferPoolManager | `buffer_pool_manager.*` | Fixed array of frames; page table (page id -> frame); free list; `FetchPage`, `NewPage`, `UnpinPage`, `FlushPage`, `DeletePage`; hit/miss counters. Thread-safe since M3 (one pool mutex, ADR 0021). |
| PageGuard | `page_guard.h` | RAII wrapper: unpins the page automatically when it goes out of scope, so a forgotten `UnpinPage` cannot leak a pinned frame. |
| B+ tree | `b_plus_tree_page.h`, `b_plus_tree.*` | Unique keys -> `int64`. Keys are fixed-size byte strings per tree (1..256 bytes) compared with memcmp (M5, ADR 0025); an `int64` API encodes keys big-endian with the sign bit flipped. Search, insert with splits, delete with borrow/merge, range iterator over the leaf chain. |
| Extendible hash | `hash_table_page.h`, `extendible_hash_table.*` | Point lookups; directory doubles and buckets split as the table grows. |
| LRU cache (standalone) | `lru_cache.h` | Learning exercise kept from project3: a generic key/value LRU cache. Not used by the engine. |
| Page header | `page_header.h` | First 8 bytes of every page: `page_lsn`, the LSN of the last logged change the page contains. |
| Log records | `log_record.*`, `crc32.h` | Record types, binary format with a CRC-32 per record, serialization with bounds-checked decoding. |
| LogManager | `log_manager.*` | Append-only log file; LSN = byte offset. Buffered appends, `FlushUntil(lsn)` = write + fsync. Reads records back for rollback and recovery. |
| PageGuard logging | `page_guard.*` | `BeginWrite(txn)` snapshots a page; on release the changed byte range becomes one `PAGE_WRITE` record and the page LSN is stamped. |
| WAL rule | `buffer_pool_manager.cpp` (`WriteBack`) | Before any dirty page is written: `FlushUntil(page_lsn)`. |
| Transactions | `transaction.h`, `transaction_manager.*` | Begin (BEGIN record), Commit (COMMIT record + fsync = the commit point), Abort (undo newest-first, then ABORT). Locks since M4 (strict 2PL); since M9 BEGIN is written lazily and read-only transactions write nothing. |
| Recovery | `recovery_manager.*` | Analysis (valid log end, losers), redo (repeat history with page LSNs), undo (all losers newest-first, CLRs). `UndoRecord` is shared with runtime rollback. |
| Database | `database.*` | Opens `<prefix>.db/.wal/.master`, runs recovery, takes sharp checkpoints (also after recovery and on close). |
| Page latches | `page.h`, `page_guard.*` | `std::shared_mutex` per frame; guards in read, write or unlatched mode; `TryFetchPageRead` for scans. |
| Concurrent B+ tree | `b_plus_tree.*` | Read crabbing; optimistic writes with pessimistic fallback; OP_END logged before latches are released. |
| Lock manager | `lock_types.*`, `lock_manager.*` | IS/IX/S/X on trees and key values; FIFO queues with upgrades; waits-for graph deadlock detection (youngest victim). |
| TransactionalTree | `transactional_tree.*` | Takes the locks each operation needs for the transaction's isolation level, then calls the B+ tree. |
| Schema and rows | `schema.*`, `rid.h` | INTEGER and VARCHAR(n) columns with NULL; row format (null bitmap, fixed part, strings); RID = (page, slot). |
| Index keys | `key_codec.*` | Column values -> memcmp-ordered key bytes, plus the RID (or zeros for UNIQUE) as suffix (ADR 0025). |
| Slotted page | `slotted_page.*` | Variable-length rows; slots stay put while rows move (compaction); tombstones record the deleting transaction. |
| Table heap | `table_heap.*` | A table's rows in a chain of slotted pages; logged insert/delete with logical undo by RID (ADR 0026). |
| Catalog | `catalog.*` | Page 0 header + three system tables (`mdb_tables`, `mdb_columns`, `mdb_indexes`); CREATE TABLE / CREATE INDEX in their own transaction (ADR 0027). |
| TableManager | `table_manager.*` | Insert / Delete / DeleteIf / Get / Scan(Each) / IndexScan(Each) inside a transaction: keeps the heap and every index in step; table, row and unique-key locks (ADR 0028). |
| SQL lexer and parser | `sql/lexer.*`, `sql/parser.*`, `sql/ast.h` | Tokens with positions; recursive descent, one function per rule; errors say what, found and where (ADR 0006). |
| Binder and expressions | `sql/binder.*`, `sql/expression.*` | Names -> row positions, type checks; evaluation with three-valued logic and overflow checks. |
| Statistics | `sql/stats.*` | Rows, pages, min / max / distinct / NULLs per column; ANALYZE or automatic after 20% change. |
| Planner | `sql/planner.*` | Cost model (calibrated on `bench_sql`): access path, join order and method, sort elimination, LIMIT budget (ADR 0029). |
| Executors | `sql/executor.*` | Volcano iterators that double as plan nodes: SeqScan, IndexScan, Filter, NestedLoopJoin, IndexNestedLoopJoin, Sort, Limit, Count, Project (ADR 0030). |
| Session | `sql/session.*` | Runs SQL text: autocommit or BEGIN/COMMIT/ROLLBACK, DML, DDL, EXPLAIN [ANALYZE]; errors as results (ADR 0031). |
| SQL shell | `tools/sql_shell.cpp` | `minidb_sql <db>`: interactive or scripted SQL. |
| Event log | `events.*` | Ring buffer of the last 4,096 engine events (evict, page write, split, merge, log flush, checkpoint, commit, abort, lock wait, deadlock, query, crash lab) plus exact per-type counters. Layers publish; the API reads. |
| Statement deadline | `sql/deadline.*` | A thread-local deadline set per statement; executors and DML loops call `CheckDeadline()` and stop with "statement timeout". |
| Session policy | `sql/session.*` (`SessionPolicy`) | Per-visitor table namespace, shared tables read-only, table / row / result limits, timeout (ADR 0032). |
| JSON writer | `server/src/json.cpp` | Builds responses: commas, escaping, invalid UTF-8 replaced, SQL integers beyond ±2^53 as strings. |
| Visitors | `server/src/visitors.cpp` | Tokens, one SQL session each, rate limits, idle sweeper that drops their tables. |
| API | `server/src/api.cpp` | cpp-httplib routes ([API.md](API.md)): query, tables, tree, buffer pool, WAL, metrics, SSE, crash lab; CORS and limits (ADR 0034). |
| Crash lab | `server/src/crash_lab.cpp`, `crashlab_worker.cpp` | Runs, SIGKILLs and recovers a separate worker process, then verifies its data (ADR 0033). |
| Seed data | `server/src/seed.cpp` | The shared tables `users`, `orders`, `products` with their indexes (deterministic). |
| Checkpointer | `server/src/checkpointer.cpp` | Checkpoints after every 8 MB of log, so quiet checkpoints keep truncating it (M9). |
| Load test | `server/src/load_test.cpp` | A bounded workload in the server's engine: ops/s, p50 / p99 per 250 ms window (ADR 0035). |
| Search path | `b_plus_tree.*` (`SearchPath`) | The pages a lookup visits, for the tree view's animation. |
| Dashboard | `web/src/` | React app: console, tree, buffer pool & log, crash lab, performance; one SSE store (ADR 0036). |

## 4. Data flow: life of an index operation

All three operations start the same way: read the root id from the tree's header page, then walk
down. A `PageGuard` pins each page and unpins it automatically when it goes out of scope.

### 4.1 Inside every page access (`FetchPage`)

```mermaid
sequenceDiagram
    participant C as Caller (tree / hash)
    participant B as BufferPoolManager
    participant R as Replacer (LRU or LRU-2)
    participant D as DiskManager
    C->>B: FetchPage(page_id)
    alt page_table has page_id (hit)
        B->>B: hits++, pin_count++
        B->>R: RecordAccess(frame), Pin(frame)
    else miss
        B->>B: misses++
        alt free_list not empty
            B->>B: take a never-used frame
        else
            B->>R: Victim()
            R-->>B: frame f (unpinned), or none -> BufferPoolFullError
            opt victim is dirty
                B->>D: WritePage(old page id, frame f)
            end
            B->>B: erase old page id from page_table
        end
        B->>D: ReadPage(page_id) into frame f
        B->>B: pin_count = 1, dirty = false, page_table[page_id] = f
        B->>R: RecordAccess(f)
    end
    B-->>C: Page*
    Note over C,B: later: UnpinPage(page_id, dirty), at pin 0 -> Replacer.Unpin(frame)
```

### 4.2 Life of a Find

```mermaid
sequenceDiagram
    participant T as BPlusTree::Find(key)
    participant B as BufferPoolManager
    T->>B: fetch header page, read root_page_id, unpin
    alt root is invalid
        T-->>T: return nullopt (empty tree)
    end
    T->>B: fetch root
    loop while node is internal
        T->>T: ChildIndex(key) = upper_bound(separators) - 1
        T->>B: fetch child (pinned)
        T->>B: unpin parent (guard move-assignment)
    end
    T->>T: leaf.LowerBound(key), keys[i] == key ?
    T->>B: unpin leaf (guard destructor)
    T-->>T: value or nullopt
```
Cost: exactly `1 + Height()` page accesses (tested by `FindTouchesHeaderPlusOnePagePerLevel`).
At most two pages are pinned at any moment.

### 4.3 Life of an Insert

```mermaid
sequenceDiagram
    participant T as BPlusTree::Insert(key, value)
    participant B as BufferPoolManager
    T->>B: read root id from header
    alt empty tree
        T->>B: NewPage -> leaf root with one key, header.root = leaf
    end
    loop walk down
        T->>T: push internal page id onto path
        T->>B: fetch child
    end
    alt key already in leaf
        T-->>T: return false (unique keys)
    else leaf has room
        T->>T: shift tail right, write key, MarkDirty
    else leaf full: SPLIT
        T->>B: NewPage (right leaf) FIRST, so a full pool fails before any change
        T->>T: left keeps ceil((n+1)/2), right gets the rest
        T->>T: fix leaf chain: left -> right -> old next
        T->>T: separator = right.keys[0] (COPY UP: stays in the leaf)
        T->>T: InsertIntoParent(path, left, separator, right)
        loop while parent is full
            T->>B: NewPage (sibling internal)
            T->>T: split, middle key is PUSHED UP (kept in neither half)
        end
        opt split reached the root
            T->>B: NewPage (new root with 2 children), header.root = new root
            Note over T: the only way the tree gets taller
        end
    end
```

### 4.4 Life of a Remove

```mermaid
sequenceDiagram
    participant T as BPlusTree::Remove(key)
    participant B as BufferPoolManager
    T->>B: walk down, recording (page id, child index) per level
    alt key not in leaf
        T-->>T: return false
    end
    T->>T: shift tail left, size--
    alt leaf is the root
        opt size == 0
            T->>B: header.root = invalid, DeletePage(leaf)
        end
    else size >= ceil(leaf_max / 2)
        T-->>T: done
    else leaf underflow
        alt left sibling has spare key
            T->>T: borrow its last key, parent separator = leaf.keys[0]
        else right sibling has spare key
            T->>T: borrow its first key, parent separator = right.keys[0]
        else MERGE
            T->>T: pour right leaf into left, fix leaf chain
            T->>T: remove separator + child from parent
            T->>B: DeletePage(right leaf)
            loop parent now underfull (walk up the path)
                T->>T: borrow by rotating through grandparent, or MERGE (separator PULLED DOWN)
            end
            opt root left with 1 child
                T->>B: header.root = that child, DeletePage(old root)
                Note over T: the only way the tree gets shorter
            end
        end
    end
```

### 4.5 Life of a logged write and a commit

```mermaid
sequenceDiagram
    participant T as BPlusTree::Insert(k, v, txn)
    participant G as PageGuard
    participant L as LogManager
    participant B as BufferPoolManager
    participant TM as TransactionManager
    T->>G: BeginWrite(txn) (snapshot the 4 KB page)
    T->>T: modify the leaf in place
    G->>G: on release: diff page vs snapshot
    G->>L: Append PAGE_WRITE(page, offset, before, after), prev_lsn = txn.prev_lsn
    L-->>G: LSN, the record sits in the 1 MiB log buffer
    G->>G: page_lsn = LSN
    G->>B: UnpinPage(dirty)
    T->>L: Append OP_END(insert, tree, k, v, undo_next)
    TM->>L: Commit: Append COMMIT, then FlushUntil(commit LSN) = write + fsync
    Note over TM,L: the transaction is durable only when this fsync returns
    B->>L: later, evicting the dirty leaf: FlushUntil(page_lsn) first (WAL rule)
    B->>B: then write the page to the data file
```

### 4.6 Crash and recovery

```mermaid
sequenceDiagram
    participant D as Database (open)
    participant M as master record
    participant L as log
    participant R as RecoveryManager
    participant B as Buffer pool
    D->>M: read last checkpoint LSN (missing or bad CRC -> start of log)
    D->>R: Recover(checkpoint LSN)
    R->>L: ANALYSIS: scan forward, stop at the first record with a bad size or CRC
    R->>L: cut off the torn tail, if any
    R->>R: losers = transactions with no COMMIT or ABORT
    R->>L: REDO: scan again, for each PAGE_WRITE / CLR_PAGE
    R->>B: if page_lsn < record LSN, apply the after-image, set page_lsn
    R->>R: UNDO 1: every loser's UNFINISHED operation first (its newest PAGE_WRITEs), physically
    R->>R: UNDO 2: max-heap of each loser's next LSN, always undo the newest record
    alt PAGE_WRITE (operation never finished)
        R->>B: write the before-image, log CLR_PAGE(undo_next = prev_lsn)
    else OP_END (finished operation)
        R->>B: run the inverse operation (its page writes are logged), log CLR(undo_next)
    else CLR or CLR_PAGE
        R->>R: jump to undo_next (never undo a compensation)
    end
    R->>L: ABORT for each loser, force the log
    D->>D: take a checkpoint, then accept new work
```
Two rules found by the 4-thread crash tests in M5:
- **The log found at open is fsynced before recovery uses it.** A killed process can leave log bytes that
  reached the OS but were never synced; recovery would otherwise write data pages built from them, and a
  later power loss could remove the records while the pages keep their effects.
- **Unfinished operations are undone before any logical undo.** Physical undo is only safe while nobody
  else has changed the page. During normal running nobody did (the operation held its latches until the
  crash), but recovery's own logical undos are new operations that can borrow from or merge with that
  page. One newest-first pass over all losers ran another loser's later logical undo first.

### 4.6b Life of a row insert (M5)

```mermaid
sequenceDiagram
    participant App as caller
    participant TM as TableManager
    participant LM as LockManager
    participant H as TableHeap
    participant I as each index (B+ tree)
    App->>TM: Insert(txn, users, row)
    TM->>TM: validate the row against the schema
    TM->>LM: IX on the table, then read the index list
    TM->>LM: X on each UNIQUE key value (hash)
    TM->>H: Insert(row bytes): slotted page, PAGE_WRITE + OP_END(heap insert, RID)
    TM->>LM: X on the new row (RID)
    loop every index
        TM->>I: Insert(encoded key + RID suffix -> RID): PAGE_WRITE(s) + OP_END
    end
    Note over TM,I: a UNIQUE conflict: remove what this statement added, then DuplicateKeyError
```

### 4.6c Life of a SQL query (M6)

```mermaid
sequenceDiagram
    participant C as client
    participant S as Session
    participant P as Parser
    participant B as Binder
    participant PL as Planner (+ statistics)
    participant E as Executors
    participant TM as TableManager
    C->>S: "SELECT name FROM users WHERE age > 30 ORDER BY age LIMIT 5"
    S->>P: tokens -> AST (or "expected ... at line 1, column 27")
    S->>S: autocommit: Begin(SERIALIZABLE)
    S->>PL: PlanSelect(AST)
    PL->>B: bind names and types
    PL->>PL: candidates: full scan, index on age (ordered), cost incl. sort and LIMIT
    PL-->>S: Limit 5 -> Project name -> IndexScan users_age (stop after 5)
    S->>E: Open / Next until done
    E->>TM: IndexScanEach (S on the table, stops after 5 rows)
    S->>S: Commit (releases the read lock)
    S-->>C: rows (or the plan, for EXPLAIN)
```

UPDATE / DELETE: the planner picks the access path for the WHERE; the session collects the matching RIDs,
then for each calls `DeleteIf` (X lock, re-read, re-check WHERE) and, for UPDATE, inserts the new version
computed from the locked row.

### 4.6d Life of an API request (M7)

```mermaid
sequenceDiagram
    participant B as browser
    participant H as httplib worker thread
    participant V as VisitorManager
    participant S as visitor's Session
    participant E as EventLog
    B->>H: POST /api/query (X-Visitor-Token, body = SQL)
    H->>V: Find(token)  (401 if unknown)
    H->>H: token bucket (429), try-lock the visitor's mutex (409 if busy)
    H->>S: Execute(sql) under the visitor's policy and a 2 s deadline
    S-->>H: QueryResult (ok or error, rows capped at 1,000)
    H->>E: Publish(query, engine time, ok, kind)
    H-->>B: 200 JSON
    Note over B,E: separately, every 250 ms each /api/events stream sends<br/>EventLog.Since(cursor) + all counters as one SSE message
```

### 4.6e Life of a crash-lab run (M7)

```mermaid
sequenceDiagram
    participant B as browser
    participant L as CrashLab thread
    participant W as worker process
    participant R as recovery process
    B->>L: POST /api/crashlab/run (202)
    L->>W: fork + execv "minidb_crashlab work"
    W-->>L: "ready", "committed N" (pipe)
    L->>W: after 0.3 to 1.5 s: SIGKILL, then waitpid
    L->>R: fork + execv "minidb_crashlab recover"
    R->>R: open the database = analysis, redo, undo
    R-->>L: recovery stats, total = 20000, consistent
    B->>L: GET /api/crashlab (poll) or watch crash_lab events
```

### 4.6f The dashboard's data flow (M8)

```mermaid
flowchart LR
    SSE["GET /api/events (one per page)"] --> STORE["live store: counters, 60 s history, last 300 events"]
    STORE --> HDR["header rates"]
    STORE --> FEED["event feed"]
    STORE -->|"split / merge on a shown page"| TREE["tree tab: refetch /api/tree"]
    STORE -->|"evict events"| POOL["pool tab: flash frames"]
    POLL["polling while the tab is shown"] --> POOL
    POLL --> CRASH["crash lab / load test progress"]
    CONSOLE["console"] -->|"POST /api/query (token)"| API["API"]
```

### 4.7 Life of a transaction with locks

```mermaid
sequenceDiagram
    participant App as caller
    participant TT as TransactionalTree
    participant LM as LockManager
    participant T as BPlusTree
    participant TM as TransactionManager
    App->>TM: Begin(SERIALIZABLE)
    App->>TT: Get(txn, 7)
    TT->>LM: IS on tree, S on key 7 (wait if a writer holds X)
    TT->>T: Find(7) (page latches only, briefly)
    App->>TT: Put(txn, 7, v)
    TT->>LM: IX on tree, upgrade key 7 to X (wait for other readers, or become a deadlock victim)
    TT->>T: Remove + Insert, logged (PAGE_WRITE, OP_END)
    App->>TM: Commit
    TM->>TM: COMMIT record + fsync
    TM->>LM: ReleaseAll (only now: strict 2PL)
```
Locks are always taken before any page latch, so no thread waits for a lock (which can take as long as
another transaction) while holding a latch.

## 5. Threading model

**Analogy.** Several librarians work at once. The desk clerk (buffer pool mutex) hands out boxes one
request at a time. Each box has a sign-out sheet (page latch): many may read it together, only one may
write in it, and nobody reads while someone writes. To reach a shelf, a librarian holds a signpost card
until they hold the next one (crabbing).

### 5.1 What protects what
| Lock | Type | Protects | Held for |
|---|---|---|---|
| Checkpoint latch (`BufferPoolManager::CheckpointLatch`) | `shared_mutex` | the "no operation half-done" state a sharp checkpoint needs | shared by each index write operation; exclusive by `Database::Checkpoint` |
| Hash directory latch | `shared_mutex` (in memory) | global depth, directory pages | shared for Find/Insert/Remove; exclusive for split/doubling |
| Page latch (one per frame) | `shared_mutex` | the page's 4 KB of bytes | shared to read, exclusive to write; held page by page (crabbing) |
| Buffer pool mutex | `mutex` | page table, free list, replacer, pin counts, dirty flags | each `FetchPage`/`UnpinPage` call, including disk I/O on a miss |
| Log mutex | `mutex` | log buffer, LSN assignment, file writes and fsync | each append / flush / read |
| Transaction manager mutex | `mutex` | table of running transactions, next id | each begin / commit / abort bookkeeping |
| Lock manager mutex | `mutex` (+ one condition variable per lock queue) | lock queues, transactions' lock sets | each lock / unlock call; released while waiting |
| Transaction locks (logical, M4) | lock manager | tree / key values for a transaction | until commit is durable or rollback finished |
| Table locks (logical, M5) | lock manager | table (S for reads, IX for writes), rows (X by RID), unique key values (X) | as above; READ COMMITTED read locks: one statement |
| Catalog latch | `shared_mutex` + DDL `mutex` | the in-memory table/index lists | shared per lookup; exclusive while DDL publishes |
| Statistics mutex | `mutex` | the planner's per-table statistics | each lookup / update (the ANALYZE scan runs outside it) |
| Session | none (one per client thread) | its open transaction | - |
| Event log mutex | `mutex` | the ring buffer (counters are atomics) | each publish / read; a leaf: nothing is called while holding it |
| Visitor mutex (M7) | `mutex` | one visitor's session | a whole request (try-lock: a second request gets 409); the sweeper waits for it |
| Visitor manager mutex | `mutex` | the token -> visitor map, per-IP counts | each lookup / create; released before touching a visitor |
| Crash lab mutex | `mutex` | the run's status and log | each status change; not held while publishing events or waiting for processes |

**Lock hierarchy** (always acquired in this order, never the reverse, so no cycle is possible):
transaction locks (all taken before the operation starts) -> checkpoint latch -> hash directory latch ->
page latches (tree order: parent before child) -> buffer pool mutex -> log mutex -> event log mutex. The lock
manager's own mutex is never held while calling anything else except the event log. The event log mutex is
last in every chain, because publishing must be safe from anywhere. In the server, a visitor's mutex comes
before everything in the engine. Cycles among transaction locks themselves are
possible (that is a deadlock) and are broken by the detector. Rules: pin, then latch; unlatch, then unpin; never wait for a page latch
while holding the pool mutex.

### 5.2 B+ tree latch crabbing (ADR 0022)

```mermaid
sequenceDiagram
    participant W as Insert(key) [optimistic]
    participant H as header page
    participant R as root
    participant P as parent
    participant L as leaf
    W->>H: read latch
    W->>R: read latch
    W->>H: release
    W->>P: read latch
    W->>R: release
    W->>L: write latch (parent still read-latched, so L cannot be split meanwhile)
    W->>P: release
    alt leaf has room
        W->>L: BeginWrite, insert, log PAGE_WRITE and OP_END
        W->>L: release
    else leaf full
        W->>L: release, restart PESSIMISTIC: write latches from the header down, releasing all above the lowest safe node
    end
```
- Every page an operation changed stays write-latched until its page records and OP_END are logged
  (required by physical undo, ADR 0017). A failed operation restores its pages before releasing them.
- Borrow/merge latch the left sibling while holding the node: safe because we hold the parent.
- Scans move right with a try-latch and re-descend on contention (writers may latch right-to-left).

### 5.3 Measured scaling (shared 4-vCPU VM, `bench/results/concurrency_2026-12-09.md`)
The engine is correct under concurrency (TSan-clean; 4-thread crash tests) but does **not** speed up with
threads: one thread does 1.6-1.9M B+ tree ops/s, two threads 0.23-0.36M. The buffer pool's single mutex
is the bottleneck: on its own it falls from 22.6M to 2.25M page accesses/s from one thread to two
(ADR 0021). Optimistic crabbing is still 1.9-3.8x faster than pessimistic at 4 threads.

## 6. On-disk formats

### 6.1 Data file

```
offset 0         4096        8192        ...   p*4096
       | page 0  | page 1    | page 2    | ... | page p |
```
A page's id is its index in the file. **Page 0** (M5) is the database header:
`page_lsn | "MDBCAT01" | first page of mdb_tables | of mdb_columns | of mdb_indexes`. Every other
structure (tree, hash table, table heap) keeps its own header or first page, found through the catalog.

### 6.2 Page header (every page)

```
offset 0: page_lsn (uint64)    LSN of the last log record whose change this page contains
```

### 6.3 B+ tree pages (all 4096 bytes)

```
PageHeader (8) | NodeHeader (16): type:int32 | size:int32 | next_leaf:int32 | key_size:int32

Leaf:      24 | keys[cap * key_size] | values[cap]: int64      cap = (4096 - 24) / (key_size + 8)
Internal:  24 | keys[cap * key_size] | children[cap]: page_id  cap = (4096 - 24) / (key_size + 4)
           (8-byte keys: 254 entries per leaf, 339 children per internal node, as before M5)
TreeHeaderPage: page_lsn | root_page_id | leaf_max_size | internal_max_size | key_size
```
Keys and values are separate arrays so binary search only touches the keys (fewer cache lines).
Node structs are read directly from the page buffer; `static_assert`s check they fit in 4 KB and
are standard-layout and trivially copyable.

### 6.4 Extendible hash pages

```
HashMetaPage:      page_lsn | global_depth | bucket_max_size | num_dir_pages | reserved | dir_pages[1018]
HashDirectoryPage: page_lsn | buckets[512] (bucket page ids; a power of two, so doubling can copy pages)
HashBucketPage:    page_lsn | local_depth | size | keys[255] | values[255]   (unsorted, linear scan)
```
Maximum global depth is 18 (2^18 directory entries = 512 directory pages). The hash table does not
log its changes (it is not used by the SQL layer); with a log manager attached its unlogged writes are
refused (`MarkDirty` throws).

### 6.5 Log file (`<prefix>.wal`)

```
offset 0: file header (24 bytes, format version 2, M9):
          "MDBWAL01" | version:u8 = 2 | reserved:7 | base_lsn:u64
offset 24: first record, whose LSN is base_lsn; LSN x is at offset 24 + (x - base_lsn)
          (a new log has base_lsn = 24, so LSN = offset until the first truncation)
version 1 (before M9): 16-byte header, first record at 16, LSN = offset; still read.

record header (40 bytes):
  size:u32 | crc32:u32 | lsn:u64 | prev_lsn:u64 | txn_id:u64 | type:u16 | reserved:6 bytes
payload by type:
  BEGIN, COMMIT, ABORT  -
  PAGE_WRITE            page_id:i32 | offset:u16 | len:u16 | before[len] | after[len]
  CLR_PAGE              page_id:i32 | offset:u16 | len:u16 | undo_next:u64 | after[len]
  OP_END                op:u8 | pad:1 | key_len:u16 | op_page:i32 | value:i64 | undo_next:u64 | key[key_len]
                        op 1/2 = tree insert/remove (op_page = tree header page, key = key bytes)
                        op 3/4 = heap insert/delete (op_page = row's page, value = slot, no key)
  CLR                   undo_next:u64
  CHECKPOINT            next_txn_id:u64 | count:u32 | (txn_id:u64, last_lsn:u64) x count
```
The CRC covers the whole record with the crc field set to 0. A record that is short, has an impossible
size, a bad CRC, or leftover bytes ends the valid log.

**Truncation (M9, ADR 0037).** A checkpoint that lists no running transaction is taken with writers held off
and all pages flushed, so no earlier record can be needed for redo or undo. The log is then rewritten as just
that checkpoint record: a new file (header with base_lsn = the checkpoint's LSN, then the record) is fsynced,
renamed over `<prefix>.wal`, and the directory is fsynced. LSNs never go back, so page LSNs on disk still
compare correctly with new records. A leftover `<prefix>.wal.tmp` (crash before the rename) is deleted at open.

**Read-only transactions (M9).** A transaction's BEGIN is written just before its first real record; a
transaction that never writes has no records, no COMMIT and no fsync.

### 6.6 Master record (`<prefix>.master`, 24 bytes)

```
"MDBMSTR1" | checkpoint LSN:u64 | crc32 of the first 16 bytes:u32 | pad:u32
```
Replaced atomically (temp file, fsync, rename, fsync directory).

### 6.7 Slotted (table heap) pages (M5)

```
page_lsn (8) | page_type = 3 (4) | next_page (4) | num_slots (2) | free_end (2) | reserved (4)
slot array from byte 24: (offset:u16, length:u16) per slot; offset 0 = free slot
rows from free_end to 4096: [deleted_by:u64][row bytes]; deleted_by 0 = live, else the deleting txn
row bytes: null bitmap | fixed part (INTEGER 8 bytes; VARCHAR offset:u16 + length:u16) | strings
```
Largest row: 4060 bytes. A RID is (page, slot) and never changes for the row's life.

### 6.8 Index keys (M5)

```
per key column: 0x00 (NULL) or 0x01, then INTEGER: 8 bytes big-endian, sign bit flipped
                                         VARCHAR(n): n bytes, padded with 0x00
suffix: 8 bytes, the RID (non-unique), or zeros (UNIQUE, unless a key column is NULL)
```

## 7. Build and test

```bash
cmake -B build -G Ninja && cmake --build build && ctest --test-dir build
cmake -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DENABLE_SANITIZERS=ON -DMINIDB_BUILD_BENCH=OFF
cmake -B build-tsan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DENABLE_TSAN=ON -DMINIDB_BUILD_BENCH=OFF
```

The dashboard: `cd web && npm ci && npm test && npm run build && npm run e2e` (the end-to-end tests start a
fresh `minidb_server` from `../build`).

The server is built by default (`-DMINIDB_BUILD_SERVER=OFF` to skip it; CMake fetches cpp-httplib).
Its tests (`server_tests`) start a real server on a free local port and run real crash-lab runs.

## 7b. Deployment (M10)

The server runs as one container (`deploy/Dockerfile`) behind Caddy on an Oracle Cloud VM; the dashboard is a static
site on Vercel. CI builds and smoke-tests one image per commit and deploys it over SSH with automatic rollback
(ADR 0038). Diagram, costs and steps: [DEPLOYMENT.md](DEPLOYMENT.md); operations: [RUNBOOK.md](RUNBOOK.md).

## 8. Decisions

Every technology and design choice is recorded in [`docs/adr/`](adr/).
