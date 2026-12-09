# 0005: Live updates via Server-Sent Events

- **Status:** Accepted
- **Date:** 2026-12-08
- **Milestone:** M0 (implemented in M7)

## Context
The dashboard shows engine activity live: page hits, misses and evictions, tree splits and merges,
WAL appends and flushes, throughput. Data flows server -> browser. Browser -> server actions (run a
query, start a load test) are ordinary HTTP requests.

## Decision
Use Server-Sent Events (`text/event-stream`) for the live feed, with sampling and throttling on the
server (batching events into at most N messages per second) so the browser is not flooded.

## Alternatives considered
| Option | Why rejected |
|---|---|
| WebSockets | Full duplex, but we do not need browser -> server on the stream. Needs an upgrade handshake, framing and its own reconnect logic; more code on both sides. |
| Polling (`GET /metrics` every second) | Simple, but misses short-lived events (a split between two polls) and wastes requests when idle. Kept as a fallback for the status bar. |
| Long polling | Re-implements what SSE gives natively, with more edge cases. |

## Consequences and trade-offs
- The browser's built-in `EventSource` reconnects automatically after a server restart, which suits
  the crash demo.
- SSE is text-only and one-way; that matches our use.
- Each SSE client holds a server thread (ADR 0004), so the number of clients is capped.

## How I would explain this in an interview
The live feed only goes from server to browser, so SSE is the simplest fit: it is plain HTTP, and the
browser reconnects on its own, which matters when the crash demo kills the server. I throttle on the
server side so a burst of page events becomes a few batched messages per second.

## Outcome (M7)
`GET /api/events` sends one batched `tick` message every 250 ms per viewer, holding the new events and
all counters (ADR 0034). The crash demo no longer restarts the server (ADR 0033), so the stream stays
connected during a crash run.
