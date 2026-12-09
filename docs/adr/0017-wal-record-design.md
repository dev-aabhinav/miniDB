# 0017: What the write-ahead log records, and how undo works

- **Status:** Accepted
- **Date:** 2026-12-08
- **Milestone:** M2 (refines ADR 0007)

## Context
ADR 0007 chose WAL + simplified ARIES. This ADR fixes *what* a log record describes. Constraints:
the B+ tree code changes page bytes in place through structs (`leaf->keys[pos] = key`,
`std::copy_backward`), one tree operation can touch many pages (splits, merges), rollback must work
even after later operations reshaped those pages, and the code must stay explainable.

## Decision
1. **Redo: byte-range page records.** Index code calls `guard.BeginWrite(txn)` before modifying a
   page. The guard snapshots the page; when it is released it diffs the page against the snapshot and
   appends ONE `PAGE_WRITE` record: page id, offset, and the before and after images of the smallest byte
   range that covers every change. The record's LSN is written into the page header.
2. **Undo of finished operations is logical.** Every successful `Insert`/`Remove` ends with an `OP_END`
   record (operation, tree, key, value, and `undo_next` = the transaction's LSN before the operation).
   Rollback undoes it by running the inverse operation and writes a `CLR` whose `undo_next` skips the
   whole operation. This is ARIES's nested-top-action idea: the page-level details of a finished
   operation are never undone byte by byte.
3. **Undo of an unfinished operation is physical.** If a crash (or an exception) interrupts an
   operation, its `PAGE_WRITE`s have no `OP_END`; undo writes their before-images back, newest first,
   each with a redo-only `CLR_PAGE`.
4. **Compensation records are never undone**, so a crash during rollback or during recovery never undoes
   anything twice.

## Alternatives considered
| Option | Why rejected |
|---|---|
| Physiological records per node operation ("insert (k,v) at slot 12 of page 7"), as real engines do | Tiny records, but every node operation (insert, remove, split halves, borrow, merge, separator change) needs its own record type plus redo and undo code. Several times more code to write, test and explain. Kept as the planned optimization (see consequences). |
| Full page images for every change | Simplest possible redo, but 8 KB (before + after) per page change, always. |
| Physical undo only (byte before-images for everything) | Wrong once operations interleave: undoing transaction A's bytes on a leaf that transaction B has since split would destroy B's work. Logical undo does not care where the key lives now. |
| Logical-only logging ("insert k") with no page records | Redo would have to re-run whole tree operations on a possibly half-modified tree after a crash; there is no safe starting state. |
| Explicit log calls at every assignment in the tree | Invasive and easy to forget; the snapshot-and-diff guard catches every change automatically, and `MarkDirty()` without `BeginWrite()` throws under logging. |

## Consequences and trade-offs
- **Log volume is high (measured):** **7,170 bytes and 2.05 records per random insert**
  (`bench/results/recovery_2026-12-08.md`). Inserting into a sorted leaf shifts the tail of the key and
  value arrays, so the changed range is large, and it is logged twice (before and after). A physiological
  "insert at slot" record would be ~50 bytes. This makes the log, not the data file, the main I/O cost.
  Planned fix: per-node-operation records (decision for the owner, see M2 summary).
- Physical undo of an unfinished operation is only safe while no other operation can touch the same
  pages in between. True today (single-threaded). **Rule for M3:** a writer keeps its write latches on
  every page it modified until its operation has finished.
- Logical undo needs index knowledge in the recovery code (`UndoRecord` dispatches on the operation).
  Table operations (M5) will add their own `OpKind`s.
- Without isolation (M4), two running transactions touching the same key could make a logical undo
  meaningless. Tests keep concurrent transactions on disjoint keys until M4.

## Update (M9, ADR 0037)
Records are unchanged, but transactions that only read no longer write BEGIN/COMMIT, and the log is truncated at
quiet checkpoints, so its size is bounded by the work since the last one. The per-insert volume above remains the
main cost of writes; smaller records are still the planned optimization.

## How I would explain this in an interview
I log the changed byte range of each page for redo, and I make each index operation a unit for undo:
finished operations are undone logically (remove what was inserted), unfinished ones physically from
before-images, with compensation records so nothing is undone twice. It is ARIES's nested top action
pattern. The measured cost is a large log, about 7 KB per insert, because sorted arrays shift; real
engines use per-slot physiological records, which is my next optimization.
