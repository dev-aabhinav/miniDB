# 0019: Sharp checkpoints and an atomically replaced master record

- **Status:** Accepted
- **Date:** 2026-12-08
- **Milestone:** M2

## Context
Without checkpoints, recovery would scan and redo the whole log since the database was created.
Checkpoints bound that work. Recovery must also find the latest checkpoint quickly and safely.

## Decision
- **Sharp checkpoint**, taken between operations: force the log, write every dirty page, fsync the data
  file, then append a `CHECKPOINT` record listing the running transactions (id, last LSN) and the next
  transaction id, and force it.
- A tiny **master record** file (`<prefix>.master`: magic, checkpoint LSN, CRC) is replaced atomically
  (write temp file, fsync, `rename`, fsync the directory). A missing or damaged master record means
  "scan the whole log", which is always safe.
- Analysis and redo start at the checkpoint; undo follows `prev_lsn` chains as far back as needed (a
  transaction that began before the checkpoint is still undone completely).
- A checkpoint is taken after every recovery and on clean close.

## Alternatives considered
| Option | Why rejected |
|---|---|
| ARIES fuzzy checkpoints (record the dirty page table instead of flushing; redo starts at the oldest recLSN) | No pause to flush, the production choice. Needs a dirty page table with recLSNs maintained by the buffer pool and an analysis pass that rebuilds it. More moving parts; worth doing when checkpoints must not stall concurrent writers (after M3). |
| No master record: scan the log for the last checkpoint | Recovery would read the whole log just to find where to start. |
| Write the checkpoint LSN into a header page of the data file | That page write is not atomic with respect to the log; a torn header page would lose the pointer. A separate tiny file replaced by rename is atomic. |

## Consequences and trade-offs
- A checkpoint writes every dirty page: with a large pool, a noticeable pause (not measured yet).
- **M3:** a checkpoint waits for running write operations and keeps new ones out (checkpoint latch:
  operations shared, checkpoint exclusive). The list of running transactions is taken inside the log's
  critical section that appends the checkpoint record, so a COMMIT can never fall between taking the list
  and placing the record (which would make recovery roll back a committed transaction).
- **The log is never truncated** in M2, so the file grows forever. Truncating everything before
  min(checkpoint LSN, oldest running transaction's first LSN) is a planned addition.
- Measured recovery time is linear in the log after the checkpoint: 67.8 ms for 8.0 MB, 388.0 ms for
  71.0 MB (`bench/results/recovery_2026-12-08.md`, shared VM, warm OS cache).

## How I would explain this in an interview
My checkpoints are sharp: flush everything, then write a checkpoint record and point a tiny,
atomically-renamed master file at it, so redo can start there. Real ARIES uses fuzzy checkpoints that
record the dirty page table instead of flushing, so writers are not paused; that is the upgrade once
the engine is concurrent.
