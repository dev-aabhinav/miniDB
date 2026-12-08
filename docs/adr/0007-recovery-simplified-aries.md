# 0007: Crash recovery with a write-ahead log and simplified ARIES

- **Status:** Accepted; implemented in M2 (details in ADRs 0017, 0018, 0019, 0020)
- **Date:** 2026-12-08
- **Milestone:** M0 (implemented in M2)

## Context
After a crash (power loss, `kill -9`) committed data must survive and uncommitted changes must
disappear. The buffer pool already writes dirty pages back whenever it evicts them ("steal"), and
we do not want to force every page to disk at commit ("no-force") because that is slow.

## Decision
A write-ahead log (WAL) with LSNs, physiological log records, checkpoints, and recovery in three
passes: analysis (find active transactions and dirty pages), redo (repeat history from the oldest
needed LSN), undo (roll back losers, writing compensation log records). The buffer pool enforces the
WAL rule: a dirty page is written only after the log up to its `page_lsn` is flushed. Commit returns
only after the commit record is fsynced.

"Simplified" means: no nested top actions, no fuzzy-checkpoint subtleties beyond the basics, and a
single log file.

## Alternatives considered
| Option | Why rejected |
|---|---|
| Shadow paging (copy-on-write pages, atomically swap a root pointer) | Simple recovery, but every update copies pages, data fragments on disk, and concurrency with many writers is awkward. Not what most production databases do. |
| Redo-only logging (no-steal) | No undo pass, but dirty uncommitted pages can never be evicted, so a large transaction can fill the pool. Limits the buffer pool policy we already have. |
| Undo-only logging (force at commit) | Every commit must flush all dirty pages: slow commits, random writes. |
| Rely on `fsync` of the data file only | Not atomic across multiple pages; a crash mid-split corrupts the tree. |

## Consequences and trade-offs
- Steal + no-force gives the buffer pool freedom and fast commits; the price is the most complex
  recovery algorithm of the options.
- Every page mutation must produce a log record first, which touches the B+ tree and table code.
- Recovery time grows with the log since the last checkpoint, so checkpoints are needed.

## How I would explain this in an interview
I log every change before it reaches the data file and flush the log at commit, so committed work
can always be replayed. Because the buffer pool may write uncommitted pages early, recovery repeats
history with redo and then removes losers with undo, the ARIES approach that Postgres-style and
InnoDB-style engines are built on.
