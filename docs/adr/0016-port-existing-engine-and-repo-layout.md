# 0016: Port the existing index engine as-is; monorepo layout

- **Status:** Accepted
- **Date:** 2026-12-08
- **Milestone:** M0

## Context
`dev-aabhinav/project3` contains a working, tested single-threaded engine. miniDB adds a server, a
web app, benchmarks and deployment, all of which change together.

## Decision
- Copy the engine source, tests, tools and benchmarks into this repo without logic changes.
- The only edits are mechanical: namespace `index_engine` -> `minidb`, include path
  `index_engine/` -> `minidb/`, and the build split into `engine/` and `bench/` CMake files.
- Previous benchmark results are kept in `bench/results/` with their original dates and machine specs.
- One repository with folders `engine/ server/ web/ bench/ docs/ deploy/`.

## Alternatives considered
| Option | Why rejected |
|---|---|
| Rewrite the engine from scratch | Throws away tested code; no new learning. |
| Keep `index_engine` namespace | Confusing in a project called miniDB. |
| Git submodule pointing at project3 | Every engine change would need two commits in two repos; the engine will change a lot (WAL, latches). |
| Separate repos for engine, server, web | API changes would need coordinated releases across repos; overkill for one developer. |

## Consequences and trade-offs
- History of the engine's development stays in project3; this repo starts at the port.
- A single CI run covers everything.

## How I would explain this in an interview
I started from my own tested index engine and ported it unchanged except for renaming, so all
~100 existing tests became the safety net for the new features. Everything lives in one repo because
the engine, API and dashboard evolve together.
