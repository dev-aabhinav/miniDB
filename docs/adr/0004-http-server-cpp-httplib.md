# 0004: HTTP server is cpp-httplib, inside the engine process

- **Status:** Accepted
- **Date:** 2026-12-08
- **Milestone:** M0 (implemented in M7)

## Context
The dashboard needs a JSON API (run a query, snapshot the B+ tree, buffer pool state, metrics, load
tests) and a live event stream. The API must call the engine directly to read internal state such
as frame contents and tree nodes. Traffic is a demo: tens of users, not thousands.

## Decision
Use cpp-httplib (single header, MIT) compiled into the `minidb-server` binary, with the engine in the
same process. Live updates use Server-Sent Events (ADR 0005), which cpp-httplib supports through
chunked content providers.

## Alternatives considered
| Option | Why rejected |
|---|---|
| Boost.Beast | Very capable and async, but low-level (you build HTTP handling yourself) and pulls in Boost. Too much code to explain for a demo API. |
| Drogon | Fast, full framework (ORM, routing, coroutines); large dependency and its own build conventions. More than we need. |
| Crow | Simple Flask-like API, but historically uneven maintenance; httplib is single-header and widely used. |
| Separate Node.js gateway talking to the engine | Two processes, a second language and an IPC protocol just to expose JSON; the gateway could not read engine internals directly. |

## Consequences and trade-offs
- One header file, no extra build system; easy to read and explain.
- cpp-httplib uses a thread pool with blocking I/O: fine for tens of concurrent clients, not for
  tens of thousands. Each open SSE stream holds one worker thread, so we cap SSE clients.
- The engine must be thread-safe before the server ships (M3 comes before M7).

## How I would explain this in an interview
I embedded a header-only HTTP library in the engine process so handlers can read internal state such
as tree nodes and buffer frames directly, without an IPC layer. Its thread-per-connection model would
not scale to thousands of clients, but for a demo dashboard simplicity wins, and I cap concurrent streams.

## Outcome (M7)
Implemented in `server/` with cpp-httplib v0.18.3 (fetched and pinned by CMake). The server runs a pool
of 48 threads and caps event streams at 32 (ADR 0034). The binary is `minidb_server`. Endpoints: [API.md](../API.md).
