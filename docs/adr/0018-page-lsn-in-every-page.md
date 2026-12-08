# 0018: An 8-byte page LSN at the start of every page

- **Status:** Accepted
- **Date:** 2026-12-08
- **Milestone:** M2

## Context
Redo must be idempotent: after a crash, some pages on disk already contain a logged change and others
do not. The standard answer is to store in each page the LSN of the last change it contains. The buffer
pool also needs it for the WAL rule (flush the log up to that LSN before writing the page).

## Decision
Every page type starts with `PageHeader { lsn_t page_lsn; }` (8 bytes, offset 0). Capacities change:

| Structure | Before (M1) | After (M2) |
|---|---|---|
| B+ tree leaf | 255 entries | 254 |
| B+ tree internal | 340 children | 339 |
| Hash bucket | 255 entries | 255 (8 bytes were spare) |
| Hash directory page | 1024 entries | 512 (must stay a power of two) |
| Hash max global depth | 19 | 18 |

## Alternatives considered
| Option | Why rejected |
|---|---|
| Keep page LSNs in a separate table (in memory or another file) | Not atomic with the page write: after a crash the table and the page could disagree, which is exactly what the LSN must prevent. |
| Squeeze a 32-bit LSN into the existing 4-byte `reserved` field | LSNs are byte offsets; 32 bits caps the log at 4 GB. Hash pages had no spare field anyway. |
| Make pages 4096 + 8 bytes | Breaks alignment with OS pages and device sectors. |
| 1022 hash directory entries per page | Directory doubling copies whole pages, which only works if the entries per page is a power of two. 512 wastes half of each directory page, but directory pages are few (8 KB of directory per 2^10 entries). |

## Consequences and trade-offs
- Old `.db` files from M1 are not readable (no deployments existed, so no migration).
- The project3 benchmark results in `bench/results/` were measured with the old capacities; not re-run yet.
- Slightly lower fan-out (339 vs 340). 100,000 keys still give height 3 in every insert order (asserted by
  `AscendingDescendingAndRandomOrders`); 1M keys not re-measured yet.

## How I would explain this in an interview
Every page carries the LSN of the last change applied to it. Redo compares it with each log record's LSN,
so replaying the log twice is harmless, and the buffer pool uses it to enforce log-before-data.
It cost one entry per B+ tree node.
