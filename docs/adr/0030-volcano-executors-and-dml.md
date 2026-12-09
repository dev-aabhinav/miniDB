# 0030: Volcano executors; DML finds rows first, then changes them under locks

- **Status:** Accepted
- **Date:** 2026-12-09
- **Milestone:** M6

## Context
Plans must run with little memory for pipelines (scan -> filter -> project -> limit), support blocking
operators (sort, join inner, count), show estimated and actual rows per node for EXPLAIN ANALYZE, and
let UPDATE and DELETE work correctly under concurrency.

## Decision
- **Iterator (Volcano) model**: each operator has `Open()` and `Next(row)`; parents pull rows. Executors
  ARE the plan nodes, carrying estimates and measured rows/time.
- **Scans fetch their matching rows in `Open()`** in one pass under one read lock; a LIMIT directly above
  gives them a row budget, so the pass stops early.
- **DELETE / UPDATE**: find the matching RIDs first, then change each row. Each change takes the row's X
  lock, re-reads the row and re-checks the WHERE (`DeleteIf`), and UPDATE computes new values from that
  locked row. UPDATE = delete + insert of the new version (indexes maintained by TableManager).

## Alternatives considered
| Option | Why rejected |
|---|---|
| Vectorized / batch execution | Faster per row, but a larger, harder-to-explain engine; row-at-a-time is the classic design to learn from. |
| Fully streaming scans (no per-scan buffer) | Would hold a page latch or re-position per row across a pull boundary; buffering one scan's matches keeps latches short and code simple. |
| Changing rows while scanning | The Halloween problem: an updated row can be found again further along the scan. |
| Trusting the scan's view of the row | Under READ COMMITTED the row may have changed (or its slot been reused) before the X lock: lost updates / wrong rows. |

## Consequences and trade-offs
- A full scan under a blocking operator holds its matching rows in memory once.
- UPDATE gives rows new RIDs; fine because indexes are maintained in the same transaction.
- `SET balance = balance - 10` is safe against lost updates in every isolation level.

## How I would explain this in an interview
Executors are iterators: a parent asks its child for the next row. UPDATE and DELETE first collect the
rows that match, then for each one take the row's exclusive lock, read it again, check the WHERE again
and only then change it - that avoids both the Halloween problem and lost updates.
