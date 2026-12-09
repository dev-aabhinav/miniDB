# 0023: Hash table concurrency: directory latch plus bucket latches

- **Status:** Accepted
- **Date:** 2026-12-09
- **Milestone:** M3

## Context
The extendible hash table's directory changes shape on splits and doublings; buckets change on every
insert and remove. Splits are rare (about one per 255 inserts with full-size buckets).

## Decision
An in-memory `std::shared_mutex` for the directory. Find, Insert and Remove hold it **shared** and latch one
bucket page (read for Find, write for Insert/Remove). An Insert into a full bucket releases everything,
takes the directory latch **exclusively**, re-checks that the bucket is still full (another thread may have
split it) and splits it, then retries.

## Alternatives considered
| Option | Why rejected |
|---|---|
| One table-wide mutex | Serializes all lookups. |
| Latch directory pages individually and split under bucket latches only | Doubling changes every directory page at once; coordinating that with page latches is much more code for a rare event. |
| Lock-free hashing | Not explainable in the time available; not what disk-based engines do. |

## Consequences and trade-offs
- Normal operations run in parallel; a split briefly blocks the whole table.
- The hash table is still not logged (ADR 0017), so it is thread-safe but not crash-safe.
- Tested: 4 threads, bucket size 8 (thousands of splits, more than 5 doublings), exact contents checked.

## How I would explain this in an interview
A shared directory latch lets lookups and most inserts run in parallel with one bucket latched each; the
rare split takes the directory latch exclusively and re-checks, because the world may have changed while
it waited.
