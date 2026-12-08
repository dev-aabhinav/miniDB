# miniDB architecture

> **Version:** M1 (storage engine ported and documented). Sections marked *planned* describe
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
