# 0024: Lock granularity, the lock protocol and isolation levels

- **Status:** Accepted
- **Date:** 2026-12-09
- **Milestone:** M4

## Context
ADR 0008 chose strict two-phase locking. This ADR fixes *what* is locked, *when*, and which isolation
levels exist. Constraints: logical undo (ADR 0017) requires that nobody else changes a key a running
transaction has written; serializability requires protection against phantoms; the dashboard should be
able to demonstrate anomalies.

## Decision
- **Two levels (hierarchical locking):** a whole tree (identified by its header page) and a key **value** in
  it. Modes IS, IX, S, X with the standard compatibility matrix; no SIX (S + IX is joined to X).
- **Key values, not records:** a lock on key 7 exists even if key 7 does not. A serializable read of a
  missing key blocks its insertion (no point phantoms).
- **Scans lock the whole tree in S** (conflicts with every writer's IX): no phantoms in ranges.
- **Writes always take IX(tree) + X(key) held to the end,** at every isolation level.
- **Isolation levels:** READ UNCOMMITTED (reads take no locks), READ COMMITTED (S locks released right after
  each read), SERIALIZABLE (all locks held to the end). Default: SERIALIZABLE.
- **Release:** only after the COMMIT record is durable, or after the rollback has finished.
- **Locks before latches:** `TransactionalTree` takes all locks for an operation *before* calling the B+ tree,
  so no thread ever waits for a lock while holding a page latch (a lock wait can last a whole transaction).
- **Queues are FIFO** (a later reader does not overtake a waiting writer); upgrades jump ahead.
- **Deadlock victim = youngest in the cycle** (highest id): probably the least work lost.

## Alternatives considered
| Option | Why rejected |
|---|---|
| Key-range (next-key) locking, as InnoDB does, instead of tree-level S for scans | Lets scans and writers on different ranges run concurrently, but needs locks on gaps between keys and careful handling at page boundaries. A scan in miniDB blocks all writers of that tree: coarse but obviously correct. |
| Predicate locking | Theoretically clean, expensive to check, rarely implemented. |
| Record (RID) locks | Cannot lock a key that does not exist yet: phantoms on point reads. |
| SIX mode | Rare case (scan, then write in the same tree); joining to X is stricter but simpler. |
| Releasing locks at the COMMIT append, before the fsync (early lock release) | Faster, used with care by some systems, but others could read data a crash can still take away. |
| Wound-wait / wait-die | No detector thread, but aborts transactions that were not deadlocked. |

## Consequences and trade-offs
- Serializable is real: tests show dirty reads, non-repeatable reads and phantoms happen at weaker levels
  and are prevented at stronger ones (`engine/tests/isolation_test.cpp`); 4 threads of bank transfers keep
  the total exact under concurrent audits, and across 600 random kills (`bench/results/bank_crash_test_2026-12-09.md`).
- Hot keys under SERIALIZABLE read-then-write produce upgrade deadlocks and retries.
- A long scan blocks every writer of the tree.
- Code that calls `BPlusTree` directly bypasses locking (used by tests and internal code only).

## How I would explain this in an interview
I lock trees and key values hierarchically: writers take IX on the tree and X on the key, readers IS and S,
scans S on the whole tree, so phantoms are impossible. Locking key values rather than records also locks
keys that do not exist yet. All locks are held until the commit is durable, which also makes my logical
undo safe. Three isolation levels let me demonstrate each anomaly and its prevention in tests.
