# 0008: Strict two-phase locking with deadlock detection

- **Status:** Accepted; implemented in M4 with deadlock DETECTION (details: ADR 0024)
- **Date:** 2026-12-08
- **Milestone:** M0 (implemented in M4)

## Context
Concurrent transactions must not see each other's uncommitted data (no dirty reads) and must be
serializable for the demo's isolation tests. The engine uses in-place updates with undo via the WAL
(ADR 0007), not multiple versions per row.

## Decision
Strict 2PL: transactions take shared/exclusive locks on rows (and intention locks on tables) and
release all of them only at commit or abort. Deadlocks are found by a background thread that builds
a wait-for graph and aborts the youngest transaction in a cycle.

## Alternatives considered
| Option | Why rejected |
|---|---|
| MVCC (multi-version) | Readers never block writers, which is what Postgres and InnoDB do, but needs version chains, visibility rules and garbage collection (vacuum). A milestone on its own; noted as future work. |
| OCC (optimistic) | Cheap when conflicts are rare, but many aborts under write-heavy load (one of our benchmark workloads). Validation phase is subtle. |
| 2PL with timeout instead of detection | Simpler (abort if a lock wait exceeds T ms), but aborts non-deadlocked slow transactions and picking T is guesswork. Kept as the fallback if detection proves too complex. |
| Wait-die / wound-wait prevention | No graph needed, but aborts transactions that would never have deadlocked. |

## Consequences and trade-offs
- Readers block writers and vice versa: lower concurrency than MVCC under mixed load.
- Strict release at commit prevents cascading aborts and pairs simply with WAL undo.
- A background detector thread adds a small, bounded cost and must itself be race-free (TSan).

## How I would explain this in an interview
I used strict two-phase locking because it fits in-place updates with WAL undo and gives
serializability with no extra storage. I detect deadlocks with a wait-for graph rather than timeouts
so that only real cycles cause aborts. Real systems like Postgres use MVCC so readers do not block
writers; that is my main "next step".

## M4 outcome
- Deadlock detection was kept over timeouts: a background thread every 20 ms (5 ms in tests) builds the
  waits-for graph and aborts the youngest transaction in each cycle. Deterministic unit tests drive it
  by hand (`RunDeadlockDetection`), including a 3-way cycle and the read-then-write upgrade deadlock.
- Measured in tests: 4 threads doing read-modify-write increments on one key had 283 deadlock retries
  for 200 increments in one run (none lost); the bank-transfer test had 161 deadlock aborts. That is the
  price of 2PL on hot rows; MVCC readers would not take S locks at all.

