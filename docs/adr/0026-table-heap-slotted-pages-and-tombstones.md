# 0026: Table heap: slotted pages, tombstones, logical undo by RID

- **Status:** Accepted
- **Date:** 2026-12-09
- **Milestone:** M5

## Context
Tables hold variable-length rows that indexes point to by RID (page, slot). Rows are inserted and
deleted by concurrent transactions, any of which may roll back, and everything must survive crashes
with the existing WAL and ARIES-style recovery (ADR 0007, 0017).

## Decision
- **Slotted pages**: a slot array grows forward, row bytes grow backward; a RID names a slot, so rows can
  move inside the page (compaction) without changing their RID. A table is a **chain** of such pages;
  inserts go to the last page.
- **Delete leaves a tombstone**: the row's 8-byte header records the deleting transaction; the bytes and
  the slot stay. The space is reclaimed only once the deleter has finished (`TransactionManager::IsActive`),
  because a rollback must bring the row back at the same RID, which index entries still name.
- Each heap insert/delete is a logged **operation** like a tree operation: page changes (kPageWrite) then
  an OP_END (`kHeapInsert` / `kHeapDelete` with the RID), all while the page is write-latched. Finished
  operations are undone **logically by RID** (free the slot / clear the tombstone); unfinished ones
  physically.

## Alternatives considered
| Option | Why rejected |
|---|---|
| Physical undo of heap changes (before-images) | Wrong once another transaction has changed the same page (another row, or a compaction): restoring old bytes would erase their work. |
| Free the slot at delete time, re-insert on rollback | The rollback could get a different RID (the slot reused meanwhile), leaving index entries dangling. |
| MVCC row versions (xmin/xmax) | The right long-term model for non-blocking reads, but needs visibility rules and vacuum; strict 2PL (ADR 0008) does not need versions. The tombstone's deleter field is a first step in that direction. |
| Free-space map to reuse space in any page | Better space reuse for delete-heavy tables; deferred: inserts only use the last page (plus its reclaimed tombstones). |

## Consequences and trade-offs
- Rollback is always possible and cheap; RIDs are stable for a row's life.
- Space freed by deletes is reused only in the last page; pages are never removed from the chain.
- Reclaiming a tombstone requires knowing whether its deleter is still active: a small dependency of
  the heap on the transaction manager (passed in as a function).

## How I would explain this in an interview
Rows live in slotted pages so a row id names a slot, not a byte offset. Deletes leave tombstones until
the deleting transaction ends, because rollback has to restore the row at the same row id that the
indexes point to. Undo of a finished insert or delete is logical, by row id, because other transactions
may have rearranged the page since. Space reclamation waits for the deleter to finish, the same idea as
Postgres's vacuum waiting for old transactions.
