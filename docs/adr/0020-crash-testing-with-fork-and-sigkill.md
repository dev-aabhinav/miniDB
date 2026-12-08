# 0020: Crash testing with fork + SIGKILL and a simulated power loss

- **Status:** Accepted
- **Date:** 2026-12-08
- **Milestone:** M2

## Context
Recovery code is only trustworthy if it has been run against real crashes at many different points,
including crashes during rollback and during recovery itself. Tests must be deterministic enough for CI.

## Decision
- **Real crashes:** work runs in a `fork()`ed child that dies by `SIGKILL` (no destructors, no flushes).
  The parent then opens the database (recovery) and checks contents and `CheckIntegrity()`.
- **Exact crash points:** a test-only append observer on the log manager kills the child at a chosen
  record (the 2nd page write of a split, the 25th CLR of a rollback, the 30th CLR of a recovery).
- **Random crash points:** a loop kills children at random times on the same files; a deterministic
  workload (transaction i is a function of seed and i) tells the parent exactly what must be there.
  Verification runs on an fsynced copy so the original stays crashed for the next child.
- **Power loss:** the child publishes its durable log end through shared memory; after the kill the parent
  cuts the log at a random point between that end and the end of the file.
- **Mutation check:** injecting four bugs (no fsync at commit, no WAL rule, redo that does not re-apply,
  skipped logical undo) each made several of these tests fail.

## Alternatives considered
| Option | Why rejected |
|---|---|
| Simulate crashes in-process (skip destructors, throw) | The process keeps its memory and file descriptors; not the same as a kill. |
| dm-flakey / LazyFS / a VM power-cut harness | Can also drop or reorder unsynced data-file writes, the most realistic option. Needs root or special kernels; not available in CI. Future work. |
| Formal tools (ALICE-style crash-state exploration) | Excellent coverage of file-system orderings; heavy to set up for this scope. |

## Consequences and trade-offs
- Not covered: loss or reordering of unsynced **data-file** writes, and torn data pages (a page half
  written at power loss). Defending against torn pages needs page checksums plus full-page images in the
  log (Postgres) or a doublewrite buffer (InnoDB): documented gap.
- Results (`bench/results/crash_test_2026-12-08.md`): 1,000 kills without and 1,000 with simulated power
  loss, every recovery correct.
- Unit tests run 30 + 30 random kills plus 10 deterministic scenarios in about 2 seconds.

## How I would explain this in an interview
I crash the database for real: a forked child is SIGKILLed at random points, or at exact log records
like the middle of a B+ tree split, and recovery must reproduce exactly the committed data with a valid
tree. For power loss I also throw away an arbitrary part of the unsynced log. To make sure the tests can
fail, I injected four recovery bugs and each one was caught.
