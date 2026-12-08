# miniDB architecture

> **Version:** M2 (write-ahead log and crash recovery). Sections marked *planned* describe
> components that do not exist yet; each will be filled in by the milestone named next to it.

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
    WEB["Web dashboard (React) - planned M8"] -->|HTTP JSON + SSE| API
    API["API server (cpp-httplib) - planned M7"] --> SQL
    SQL["SQL: lexer, parser, binder, planner, executors - planned M6"] --> CAT
    CAT["Catalog + table heap (slotted pages) - planned M5"] --> TXN
    TXN["Transactions: begin/commit/abort BUILT (M2), locks planned M4"] --> IDX
    IDX["Indexes: B+ tree, extendible hash - BUILT"] --> BPM
    CAT --> BPM
    TXN --> WAL
    BPM["Buffer pool manager + LRU / LRU-2 replacer - BUILT"] --> DM
    BPM -->|"WAL rule: flush log before page"| WAL
    WAL["Write-ahead log + ARIES recovery - BUILT"] --> LOGF[("log file + master record")]
    DM["DiskManager (pread / pwrite / fsync) - BUILT"] --> DBF[("data file")]
```

Each layer only calls the layer below it. Upper layers never touch the disk directly: every page
goes through the buffer pool, which is what makes caching, the WAL rule and (later) latching
enforceable in one place.

## 3. Components built so far

| Component | Files | Responsibility |
|---|---|---|
| Config | `engine/include/minidb/config.h` | `kPageSize = 4096`, `page_id_t`, `frame_id_t`, invalid-id sentinels. |
| DiskManager | `disk_manager.{h,cpp}` | One data file; page *p* lives at byte offset *p* x 4096. `ReadPage`, `WritePage` (looping `pread`/`pwrite` to handle short I/O), `AllocatePage`, `Sync` (`fsync`). Counts reads and writes. |
| Page | `page.h` | One in-memory frame: 4 KB buffer, page id, pin count, dirty flag. |
| Replacer | `replacer.h`, `lru_replacer.*`, `lru_k_replacer.*` | Chooses a victim among *unpinned* frames. LRU is O(1) (list + hash map). LRU-K (K=2) evicts the frame whose 2nd-most-recent access is oldest; resists sequential flooding; O(log n) with ordered sets. |
| BufferPoolManager | `buffer_pool_manager.*` | Fixed array of frames; page table (page id -> frame); free list; `FetchPage`, `NewPage`, `UnpinPage`, `FlushPage`, `DeletePage`; hit/miss counters. Not thread-safe yet (M3). |
| PageGuard | `page_guard.h` | RAII wrapper: unpins the page automatically when it goes out of scope, so a forgotten `UnpinPage` cannot leak a pinned frame. |
| B+ tree | `b_plus_tree_page.h`, `b_plus_tree.*` | Unique `int64 -> int64` index. Search, insert with splits, delete with borrow/merge, range iterator over the leaf chain. |
| Extendible hash | `hash_table_page.h`, `extendible_hash_table.*` | Point lookups; directory doubles and buckets split as the table grows. |
| LRU cache (standalone) | `lru_cache.h` | Learning exercise kept from project3: a generic key/value LRU cache. Not used by the engine. |
| Page header | `page_header.h` | First 8 bytes of every page: `page_lsn`, the LSN of the last logged change the page contains. |
| Log records | `log_record.*`, `crc32.h` | Record types, binary format with a CRC-32 per record, serialization with bounds-checked decoding. |
| LogManager | `log_manager.*` | Append-only log file; LSN = byte offset. Buffered appends, `FlushUntil(lsn)` = write + fsync. Reads records back for rollback and recovery. |
| PageGuard logging | `page_guard.*` | `BeginWrite(txn)` snapshots a page; on release the changed byte range becomes one `PAGE_WRITE` record and the page LSN is stamped. |
| WAL rule | `buffer_pool_manager.cpp` (`WriteBack`) | Before any dirty page is written: `FlushUntil(page_lsn)`. |
| Transactions | `transaction.h`, `transaction_manager.*` | Begin (BEGIN record), Commit (COMMIT record + fsync = the commit point), Abort (undo newest-first, then ABORT). No locks yet (M4). |
| Recovery | `recovery_manager.*` | Analysis (valid log end, losers), redo (repeat history with page LSNs), undo (all losers newest-first, CLRs). `UndoRecord` is shared with runtime rollback. |
| Database | `database.*` | Opens `<prefix>.db/.wal/.master`, runs recovery, takes sharp checkpoints (also after recovery and on close). |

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
    R->>R: UNDO: max-heap of each loser's next LSN, always undo the newest record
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

## 5. Threading model

**Today:** single-threaded. The buffer pool, replacers, indexes, log manager and transaction manager
have no locks. Several transactions may be open at once, but they are not isolated (M4).

**Planned (M3):** one mutex protecting the buffer pool's page table and replacer; a
reader-writer latch (`std::shared_mutex`) per page for its contents; B+ tree latch crabbing
(take the child's latch, release the parent's once the child is "safe"). Constraint from M2: a writer
keeps the write latch on every page it modified until its operation finishes, so that physical undo of
an unfinished operation can never overwrite another operation's change (ADR 0017). **Latches** protect
in-memory structures for microseconds; **locks** (M4) protect rows for a whole transaction.

## 6. On-disk formats

### 6.1 Data file

```
offset 0         4096        8192        ...   p*4096
       | page 0  | page 1    | page 2    | ... | page p |
```
No file header yet; each index keeps its own header/meta page. A page's id is its index in the file.

### 6.2 Page header (every page)

```
offset 0: page_lsn (uint64)    LSN of the last log record whose change this page contains
```

### 6.3 B+ tree pages (all 4096 bytes)

```
PageHeader (8) | NodeHeader (16): type:int32 | size:int32 | next_leaf:int32 | reserved:int32

Leaf     (254 entries):  8 + 16 | keys[254]: int64 | values[254]: int64       = 24 + 4064 = 4088
Internal (339 children): 8 + 16 | keys[339]: int64 | children[339]: page_id   = 24 + 4068 = 4092
TreeHeaderPage: page_lsn | root_page_id | leaf_max_size | internal_max_size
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
offset 0: file header (16 bytes): "MDBWAL01" | version | reserved
offset 16: first record; LSN = byte offset of a record

record header (40 bytes):
  size:u32 | crc32:u32 | lsn:u64 | prev_lsn:u64 | txn_id:u64 | type:u16 | reserved:6 bytes
payload by type:
  BEGIN, COMMIT, ABORT  -
  PAGE_WRITE            page_id:i32 | offset:u16 | len:u16 | before[len] | after[len]
  CLR_PAGE              page_id:i32 | offset:u16 | len:u16 | undo_next:u64 | after[len]
  OP_END                op:u8 | pad:3 | tree_header_page:i32 | key:i64 | value:i64 | undo_next:u64
  CLR                   undo_next:u64
  CHECKPOINT            next_txn_id:u64 | count:u32 | (txn_id:u64, last_lsn:u64) x count
```
The CRC covers the whole record with the crc field set to 0. A record that is short, has an impossible
size, a bad CRC, or leftover bytes ends the valid log.

### 6.6 Master record (`<prefix>.master`, 24 bytes)

```
"MDBMSTR1" | checkpoint LSN:u64 | crc32 of the first 16 bytes:u32 | pad:u32
```
Replaced atomically (temp file, fsync, rename, fsync directory).

### 6.7 Planned formats
- **Slotted page (M5):** header, slot array growing forward, row bytes growing backward from the
  end of the page, free space in the middle.

## 7. Build and test

```bash
cmake -B build -G Ninja && cmake --build build && ctest --test-dir build
cmake -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DENABLE_SANITIZERS=ON -DMINIDB_BUILD_BENCH=OFF
cmake -B build-tsan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DENABLE_TSAN=ON -DMINIDB_BUILD_BENCH=OFF
```

## 8. Decisions

Every technology and design choice is recorded in [`docs/adr/`](adr/).
