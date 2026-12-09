# 0022: B+ tree latch crabbing, optimistic first

- **Status:** Accepted
- **Date:** 2026-12-09
- **Milestone:** M3

## Context
Several threads search, insert and delete in the same B+ tree. A split or merge changes several pages and
must look atomic to other threads. ADR 0017 adds a hard constraint: physical undo of an unfinished
operation is only correct if no other thread changed its pages in between.

## Decision
- **Readers:** crab with shared latches: latch the child, then release the parent. The header page is
  latched first, then the root (the root can only change under the header's write latch).
- **Writers, optimistic first:** shared latches down to the leaf's parent, exclusive latch on the leaf. If the
  leaf would split (insert into a full leaf) or underflow (remove from a minimum-size leaf), release
  everything and retry pessimistically.
- **Writers, pessimistic:** exclusive latches from the header page down; when a node is "safe" (an insert
  cannot split it, a remove cannot underflow it) all latches above it are released.
- **The logging rule:** every page an operation changed stays write-latched until its page records and its
  `OP_END` (or the `CLR` that closes a compensation) are in the log. If the operation fails half-way, its
  pages are restored from their snapshots before the latches go.
- **Sibling latching:** borrow/merge latch the left sibling while holding the node (right-to-left). Safe
  because every other writer that could want those siblings must pass the parent we hold write-latched,
  and readers never wait while holding a leaf.
- **Scans:** move right with a **try-latch**; on contention, release and re-descend from the root to the
  first key after the last one returned.
- **Freed pages** are dropped from the pool after all latches are released (if someone has one pinned for an
  instant, it stays an unreachable frame; page ids are never reused).
- **Checkpoints** wait for running write operations (shared/exclusive checkpoint latch).

## Alternatives considered
| Option | Why rejected |
|---|---|
| One tree-wide reader-writer lock | Simple, but writers fully serialize, and readers wait for any writer. |
| Pessimistic crabbing only | Every writer write-latches the header page: all writers serialize. Measured: 2-4x slower than optimistic at 4 threads. |
| B-link tree (Lehman-Yao: right-links + high keys, no latch coupling for readers) | Excellent concurrency, used by Postgres. Needs a high key per node and "move right" logic in every search; a larger change to the M1 node layout. Next step if the tree becomes the bottleneck (today the buffer pool is). |
| Releasing latches before logging the OP_END | Breaks physical undo: a crash in the gap lets recovery overwrite another thread's committed change. Verified: with this one change, a 4-thread crash run (seed 1) failed on its first kill with a corrupted tree; the correct code passed the same seeds. |

## Consequences and trade-offs (measured, `bench/results/concurrency_2026-12-09.md`)
- At 4 threads, optimistic beats pessimistic: 412k vs 213k ops/s (read-heavy, 1.9x), 318k vs 84k (mixed,
  3.8x), 263k vs 111k (write-heavy, 2.4x). Only 0.6-2.9% of optimistic writes had to retry.
- **Absolute scaling is negative:** 1 thread 1.6-1.9M ops/s, 2 threads 0.23-0.36M. The cause is the buffer
  pool mutex (ADR 0021): every operation takes it about 8 times.
- **More pins per operation:** a pessimistic writer pins the header, its unsafe ancestors, the leaf and up to
  two new pages per level (about 3 x height). Pools must be sized for threads x that; the engine throws
  `BufferPoolFullError` otherwise (tests sized accordingly).
- TSan: lock-order ("deadlock") reports for page latches are suppressed, because TSan names a latch by
  frame address and frames are reused for different pages; tree order is the real lock order. Data races
  and all other mutexes are still checked (`engine/tests/tsan.supp`).
- Height, Stats and CheckIntegrity latch one page at a time: exact only when no writer runs.

## How I would explain this in an interview
Reads crab down with shared latches. Writes first go down with shared latches and take an exclusive latch
only on the leaf; if the leaf would split or underflow, they restart pessimistically and hold exclusive
latches only above the lowest safe node. Because recovery may undo an unfinished operation byte by byte,
an operation keeps every page it changed latched until its end record is logged; I showed that breaking
that rule corrupts the tree under concurrent crashes. Optimistic latching was 2-4x faster at 4 threads, but
overall scaling was limited by my buffer pool's single mutex, which I measured separately.
