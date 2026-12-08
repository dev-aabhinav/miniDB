# miniDB architecture

> **Version:** M0 (repository set up, storage engine ported). Sections marked *planned* describe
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
    TXN["Transactions: lock manager, strict 2PL - planned M4"] --> IDX
    IDX["Indexes: B+ tree, extendible hash - BUILT"] --> BPM
    CAT --> BPM
    TXN --> WAL
    BPM["Buffer pool manager + LRU / LRU-2 replacer - BUILT"] --> DM
    BPM -->|"WAL rule: flush log before page"| WAL
    WAL["Write-ahead log + recovery - planned M2"] --> LOGF[("log file")]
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

## 4. Data flow: a B+ tree lookup today

```mermaid
sequenceDiagram
    participant T as BPlusTree::Find
    participant G as PageGuard
    participant B as BufferPoolManager
    participant R as Replacer
    participant D as DiskManager
    T->>G: FetchPageGuard(header page)
    G->>B: FetchPage(id)
    alt page in page table (hit)
        B->>R: Pin(frame)
    else miss
        B->>B: take frame from free list, else
        B->>R: Victim()
        R-->>B: frame f (unpinned)
        B->>D: WritePage(old page) if dirty
        B->>D: ReadPage(id) into frame f
    end
    B-->>G: Page*
    T->>T: binary search keys, pick child page id
    Note over T,G: guard for the next level replaces the old one (old page unpinned)
    T->>G: repeat until a leaf, then read value
    G->>B: UnpinPage(id, dirty=false) on scope exit
    B->>R: Unpin(frame)
```

The detailed "life of a Find / Insert / Remove" diagrams are added in M1.

## 5. Threading model

**Today:** single-threaded. The buffer pool, replacers and indexes have no locks.

**Planned (M3):** one mutex protecting the buffer pool's page table and replacer; a
reader-writer latch (`std::shared_mutex`) per page for its contents; B+ tree latch crabbing
(take the child's latch, release the parent's once the child is "safe"). **Latches** protect
in-memory structures for microseconds; **locks** (M4) protect rows for a whole transaction.

## 6. On-disk formats

### 6.1 Data file

```
offset 0         4096        8192        ...   p*4096
       | page 0  | page 1    | page 2    | ... | page p |
```
No file header yet; each index keeps its own header/meta page. A page's id is its index in the file.

### 6.2 B+ tree pages (all 4096 bytes)

```
NodeHeader (16 bytes): type:int32 | size:int32 | next_leaf:int32 | reserved:int32

Leaf     (255 entries):  header | keys[255]: int64 | values[255]: int64       = 16 + 4080 = 4096
Internal (340 children): header | keys[340]: int64 | children[340]: page_id   = 16 + 4080 = 4096
TreeHeaderPage: root_page_id | leaf_max_size | internal_max_size
```
Keys and values are separate arrays so binary search only touches the keys (fewer cache lines).
Node structs are read directly from the page buffer; `static_assert`s check they fit in 4 KB and
are standard-layout and trivially copyable.

### 6.3 Extendible hash pages

```
HashMetaPage:      global_depth | bucket_max_size | num_dir_pages | reserved | dir_pages[1020]
HashDirectoryPage: buckets[1024] (bucket page ids)
HashBucketPage:    local_depth | size | keys[255] | values[255]   (unsorted, linear scan)
```
Maximum global depth is 19 (2^19 directory entries = 512 directory pages).

### 6.4 Planned formats
- **Log record (M2):** `size | lsn | prev_lsn | txn_id | type | page_id | payload`, plus `page_lsn`
  stored in every page header.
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
