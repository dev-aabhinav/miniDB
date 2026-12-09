# 0015: A small in-container supervisor for the crash demo

- **Status:** Superseded by [ADR 0033](0033-crash-lab-worker-process.md) (M7)
- **Date:** 2026-12-08
- **Milestone:** M0 (implemented in M7/M10)

## Context
The crash-test tab must really kill the database (`SIGKILL`, no cleanup, no flush) and then restart
it so recovery runs and its log can be shown. If the HTTP server lived in the killed process, the
browser would lose contact and nobody could press "restart".

## Decision
A small supervisor process is PID 1 in the container. It runs the engine + API as a child process,
exposes `kill` and `restart` endpoints, sends a real `SIGKILL` to the child, restarts it, and relays
the child's recovery log. The supervisor never touches the data files.

## Alternatives considered
| Option | Why rejected |
|---|---|
| systemd | Not available in typical containers; heavyweight to run as PID 1. |
| supervisord | Works, but a Python dependency and a config language, and we would still need our own HTTP endpoints for kill/restart/status. |
| Platform restart policy (let the host restart the container) | Restart takes many seconds, the dashboard cannot observe it, and repeated kills may be treated as a crash loop. |
| Simulate a crash in-process (throw, or skip flushes) | Not a real crash: the OS, file descriptors and page cache would not behave as after `kill -9`. |

## Consequences and trade-offs
- Two processes and a small proxy layer, but the crash is real and observable.
- The supervisor must reap the child (`waitpid`) to avoid zombies, a classic PID 1 duty.

## How I would explain this in an interview
To make the crash demo honest I SIGKILL the real database process, so a tiny supervisor stays alive
to restart it and stream the recovery log. Recovery then runs exactly as after a power cut, because
nothing in the killed process got a chance to clean up.
