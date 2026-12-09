# 0021: One buffer pool mutex plus a reader-writer latch per page

- **Status:** Accepted for M3. Known bottleneck, measured; replacement is an open decision (see consequences).
- **Date:** 2026-12-09
- **Milestone:** M3

## Context
From M3 on, many threads use the engine at once (the API server in M7 will). Two different things need
protection: the buffer pool's **bookkeeping** (page table, free list, replacer, pin counts, dirty flags)
and each page's **bytes**.

## Decision
- **Bookkeeping:** one `std::mutex` in `BufferPoolManager`, held for the whole of `FetchPage`/`NewPage`/
  `UnpinPage`/`DeletePage`/flushes, including the disk read of a miss and the write-back of a dirty victim.
- **Bytes:** a `std::shared_mutex` (latch) per frame: shared for readers, exclusive for a writer.
- **Rules:** pin, then latch; unlatch, then unpin (a latched page is always pinned, so never evicted);
  never wait for a page latch while holding the pool mutex.
- **Lock hierarchy** (always in this order): checkpoint latch -> hash directory latch -> page latches
  (tree order) -> buffer pool mutex -> log mutex.
- Monitoring counters (hits, misses, I/O counts) are `std::atomic`.

## Alternatives considered
| Option | Why not (now) |
|---|---|
| Partitioned pool (N independent pools by page id hash, like InnoDB's `innodb_buffer_pool_instances`) | Spreads random accesses, but every B+ tree operation touches the same header and root pages, which live in one partition: the hot spot stays. |
| Postgres-style: partitioned page table under *shared* locks, atomic pin counts, CLOCK replacement with atomic usage counters (hits take no exclusive lock) | The real fix. Needs a replacer that can be updated without a lock (CLOCK), so LRU-2 as built in M1 would have to become a CLOCK variant; more subtle code to verify under TSan. |
| Release the pool mutex during disk I/O (per-frame "loading" state, waiters on a condition variable) | Helps miss-heavy workloads only; the measured problem is on hits. |
| Latches inside the pool's mutex (no separate page latches) | Would serialize all readers of a page and hold the pool mutex while index code runs. |

## Consequences and trade-offs (measured, `bench/results/concurrency_2026-12-09.md`, shared 4-vCPU VM)
- **The pool mutex is the bottleneck.** `bench_pool_contention`, all pages in memory, FetchPage+UnpinPage
  of random pages: 22.6M accesses/s with 1 thread, **2.25M with 2 (0.10x)**, 1.99M with 4. Contended
  `std::mutex` calls sleep in the kernel (futex), costing microseconds instead of nanoseconds.
- A shared latch on one hot page also costs: 17.1M -> 4.8M accesses/s from 1 to 2 threads, because
  every reader writes the same lock word, so its cache line moves between cores.
- Consequently the B+ tree does not scale with threads (ADR 0022).
- Correct and TSan-clean: 134+ tests including multi-threaded stress and 4-thread crash tests.

## How I would explain this in an interview
I protected the buffer pool's metadata with one mutex and each page's bytes with a reader-writer latch,
with a strict pin-then-latch, unlatch-then-unpin rule. Then I measured: that single mutex turned 22
million page accesses per second on one thread into 2 million on two, because contended mutexes sleep
in the kernel. Postgres avoids this with a partitioned mapping table under shared locks, atomic pin counts
and CLOCK replacement, which is the next step.
