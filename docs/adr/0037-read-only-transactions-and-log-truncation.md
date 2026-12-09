# 0037: Read-only transactions write nothing; the log restarts at quiet checkpoints

- **Status:** Accepted
- **Date:** 2026-12-09
- **Milestone:** M9 (amends ADR 0017 and ADR 0019)

## Context
Two measured problems (M7, M8):
1. Every transaction wrote BEGIN and COMMIT and fsynced at commit, including autocommit SELECTs: 20 SELECTs =
   20 fsyncs, 40 records. Reads were bound by the disk (about 11,000 point lookups/s with 4 threads, p99 ~2 ms).
2. The log was never truncated (ADR 0019): 1.59 GB after creating the demo data, growing with every write. No
   small disk could host the server.

## Decision
**Read-only transactions.** BEGIN is written lazily, by the log manager, just before a transaction's first real
record and in the same critical section, so the log looks exactly as before for writers. A transaction with no
records commits and aborts without any record or fsync. This is safe because what a reader saw was durably
committed: under strict 2PL a writer releases its locks only after its COMMIT is fsynced. Checkpoints list only
transactions that have records.

**Truncation.** Log format version 2 stores a `base_lsn` in the file header; LSN x lives at offset
`24 + (x - base_lsn)`. LSNs keep growing forever, so page LSNs already on disk stay comparable. At a checkpoint
that lists no running transaction (taken with writers held off by the checkpoint latch, after flushing all pages),
nothing before the checkpoint can be needed: no redo (pages flushed), no undo (no losers). The log is rewritten as
only the checkpoint record: new file written and fsynced, `rename` over the old log (atomic), directory fsynced.
The master record already points at that checkpoint, which is the new log's first record. A crash before the
rename leaves the old log (and a `.tmp`, deleted at open); after it, the new one. Version 1 logs are still read.
Every checkpoint carries the next transaction id; recovery takes it even in a full scan, so ids (which appear in
row tombstones on pages) are never reused.

**Checkpoints while running.** A server thread checkpoints after every 8 MB of log; seeding checkpoints every
10,000 rows and after each index.

## Alternatives considered
| Option | Why rejected |
|---|---|
| Truncate up to min(checkpoint, oldest running transaction's first LSN) at every checkpoint | Keeps a prefix of the file that must be cut in place: either copy the tail (same cost as ours, more cases) or punch holes (Linux-specific `fallocate`), and the LSN-to-offset map grows a second variable. Waiting for a quiet checkpoint is simpler and, with short transactions, frequent. |
| Segmented log (many files, delete old segments) | The real answer for large systems (PostgreSQL's WAL segments); several files, segment switching and recycling: much more code than one file with a base LSN. |
| Restart LSNs at zero after truncation | Page LSNs on disk would then be larger than new records' LSNs, and redo would skip changes it must repeat. |
| Read-only transactions declared by the user (`BEGIN READ ONLY`) | Needs syntax and discipline; detecting "wrote nothing" is automatic and catches every autocommit SELECT. |

## Consequences and trade-offs
- Measured (`bench/results/m9_readonly_and_truncation_2026-12-09.md`): reads 9,704-11,909 -> 67,995-76,805
  statements/s, p99 1.4-2.7 ms -> 154-180 µs; 20 SELECTs now cost 0 fsyncs and 0 records; the log after the
  first start is 76 bytes (was 1.59 GB), its peak during the first start ~385 MB.
- A long transaction blocks truncation until it ends; the log then grows until the next quiet checkpoint. Visitor
  transactions are rolled back after 60 s idle (ADR 0032), which bounds this in the demo.
- The remaining peak is one large transaction (building an index over 50,000 rows logs ~350 MB): only smaller log
  records (ADR 0017's planned optimization) would shrink it.
- Writers still fsync once per commit; group commit was not part of M9.
- Crash tests had to change: they cut log files by LSN, not by size. Making them check "durable end <= end of file"
  exposed an old race in torn-tail truncation's reporting (fixed: report before shrinking).

## How I would explain this in an interview
A transaction that only reads has nothing to make durable, so it no longer writes BEGIN, COMMIT or an fsync: reads
went from 11,000 to over 68,000 per second. And at a checkpoint where nothing is running, every earlier log record is
useless, so I rewrite the log as just that checkpoint record and rename it into place. LSNs keep growing, with a base
LSN in the file header, so nothing on the data pages has to change.
