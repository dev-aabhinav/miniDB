# 0033: The crash lab kills a separate worker process, not the server

- **Status:** Accepted (supersedes [ADR 0015](0015-process-supervision.md))
- **Date:** 2026-12-09
- **Milestone:** M7

## Context
ADR 0015 planned a supervisor that SIGKILLs the whole engine + API process and restarts it. Building
M7 showed the costs: every visitor's session and scratch tables would vanish on each demo, the live
event stream would drop for everyone, and the dashboard would need to talk to a supervisor through a
proxy. Owner's choice: "separate crash-lab process".

## Decision
- `minidb_crashlab work <db>` is a separate program: 4 SQL sessions doing bank transfers
  (BEGIN / UPDATE / UPDATE / COMMIT) on its **own database files**, printing "committed N" as it goes.
  Every run starts from a **fresh** lab database: its data has no value between runs (and before M9 the
  never-truncated log grew with every run).
- The server starts it with `fork` + `execv` (and `PR_SET_PDEATHSIG` so it dies with the server), lets
  it run for a random 300–1,500 ms, sends `SIGKILL`, and reaps it with `waitpid`.
- It then runs `minidb_crashlab recover <db>` in a fresh process: opening the database runs recovery,
  which prints analysis / redo / undo details, then the total is checked (exactly 20,000) and the
  index is checked against the table.
- One run at a time, at least 10 s apart. Every line goes to the run's log, the event stream, and
  `GET /api/crashlab`.

## Alternatives considered
| Option | Why rejected |
|---|---|
| Supervisor that kills the server (ADR 0015) | Every visitor loses their session and tables on each demo; the dashboard loses its connection exactly when it should show recovery. |
| Kill a thread or simulate a crash in-process | Not a real crash: other threads and the OS state survive; a thread cannot be SIGKILLed on its own. |
| `fork` without `exec` from the multithreaded server | After fork only the calling thread exists; locks held by other threads stay locked forever. `exec` starts clean. |

## Consequences and trade-offs
- The crash is real (SIGKILL, no destructors, no flush) and so is recovery, but it is a small database,
  not the one the visitor is looking at. The dashboard says so.
- The server stays up, so the dashboard can show the whole run live.
- A second binary must be shipped next to the server (the server finds it next to itself; 503 if absent).
- Power loss (lost OS page cache) is not simulated here; the engine's crash tests cover it (ADR 0020).

## How I would explain this in an interview
The crash demo SIGKILLs a separate worker process mid-transfer and recovers its database in a new
process, then proves no money was created or lost. Killing a separate process keeps the server and
everyone's sessions alive while still being a real crash. And I use fork plus exec, because forking a
multithreaded program without exec can leave locks held forever.
