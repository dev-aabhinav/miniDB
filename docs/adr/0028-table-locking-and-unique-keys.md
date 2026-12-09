# 0028: Table locking: table-level reads, row-level writes, unique-key locks

- **Status:** Accepted
- **Date:** 2026-12-09
- **Milestone:** M5

## Context
Tables add a heap plus several indexes per row. Isolation levels must behave as in M4 (ADR 0024) and
UNIQUE constraints must hold even when transactions that touched a key roll back.

## Decision
- Two levels, reusing M4's lock manager: the **table** (named by its first heap page) and its **rows**
  (named by RID).
- **Reads** (scan, index scan, get by RID): S on the table, held to commit under SERIALIZABLE, released
  after the statement under READ COMMITTED, none under READ UNCOMMITTED.
- **Writes**: IX on the table, X on the row.
- **UNIQUE keys**: writers also take X on each unique key VALUE (a 64-bit hash of the key bytes) until the
  end of the transaction. Holding it, an inserter that finds the key knows it belongs to a committed row
  (or itself): a sure duplicate. The lock also stops this anomaly: T1 deletes id 5, T2 inserts id 5, T1
  rolls back, and the table holds id 5 twice. (Found by a contended concurrency test; fixed by this lock.)
- `TableManager::Delete` returns the row it deleted, so a caller that found the RID without a lock can
  check it deleted the row it meant to (the RID's slot may have been reused meanwhile).

## Alternatives considered
| Option | Why rejected |
|---|---|
| Row-level S locks for reads | Readers would block only the rows they touch, but phantoms need key-range (next-key) locks on every index, a large step. Table S is simple and phantom-free. |
| No key locks; detect duplicates at commit | Commit-time checks would turn a constraint violation into a late abort and still miss the rollback anomaly. |
| Exact key bytes as lock names | Up to 256 bytes per lock entry; a hash is fixed-size, and a collision only causes a needless wait. |

## Consequences and trade-offs
- Correct and simple; readers and writers of the same table do not overlap (a reader waits for all
  running writers of that table). Writers of different rows proceed in parallel.
- A transaction that writes and then reads a table ends up with X on it (no SIX mode, ADR 0024).
- MVCC or key-range locks are the two ways to make readers cheaper; both are noted for later.

## How I would explain this in an interview
Reads lock the whole table in shared mode, writes take intention-exclusive on the table and exclusive on
the row, and every unique key value gets its own exclusive lock. That last lock was the fix for a bug my
concurrency test found: without it, a rolled-back delete could bring back a row whose unique key had been
taken by someone else in the meantime.
