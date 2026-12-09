# 0031: SQL sessions: autocommit, explicit transactions, errors roll back

- **Status:** Accepted
- **Date:** 2026-12-09
- **Milestone:** M6

## Context
The query console (M8) and the API (M7) run SQL from many users at once. Users need single statements
that just work, multi-statement transactions to demonstrate isolation, and predictable behaviour on errors.

## Decision
- One `Session` per client. Without BEGIN each statement is its own transaction (autocommit).
- `BEGIN [ISOLATION LEVEL ...] ... COMMIT | ROLLBACK`; default isolation SERIALIZABLE (ADR 0024).
- **Any failure inside a transaction rolls back the whole transaction** and the error says so.
- CREATE TABLE / INDEX are refused inside a transaction (they commit on their own, ADR 0027).
- `Execute` returns errors as results (message, and position for syntax errors); it does not throw.

## Alternatives considered
| Option | Why rejected |
|---|---|
| Statement-level rollback (savepoints) | Needs savepoints in the log and lock manager; a large addition. |
| PostgreSQL's "aborted transaction, ignore commands until ROLLBACK" | Same outcome, one more state for users to learn; rolling back at once is simpler to explain. |
| Default READ COMMITTED (PostgreSQL's default) | Fewer deadlocks for concurrent UPDATEs (see below), but weaker guarantees; SERIALIZABLE is the engine's default and the safer one to demonstrate. |

## Consequences and trade-offs
- Under SERIALIZABLE an UPDATE first reads the table under S, then writes under IX: two concurrent
  UPDATE transactions on one table upgrade S -> X and one becomes a deadlock victim. In the SQL transfer
  test, 4 sessions committed 139 transfers and retried 153 times. Correct (the total is always exact)
  but contended; READ COMMITTED or row-level read locks would reduce it.
- Clients must retry transactions that failed with a deadlock (the message says so).

## How I would explain this in an interview
Every statement is atomic on its own; inside BEGIN ... COMMIT any error rolls the whole transaction back,
because without savepoints there is no safe way to continue after half a statement. DDL is refused inside
transactions because it commits on its own.
