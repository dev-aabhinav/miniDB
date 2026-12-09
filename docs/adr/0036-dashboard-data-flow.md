# 0036: Dashboard data flow: one event stream, polled snapshots, a token per tab

- **Status:** Accepted
- **Date:** 2026-12-09
- **Milestone:** M8

## Context
Five tabs need live data: counters and events (everywhere), the buffer pool and log (changes constantly), the
tree (changes on splits), crash-lab and load-test progress. The server allows 32 event streams in total.

## Decision
- **One `EventSource` per page**, shared by every component through a small store (`useSyncExternalStore`):
  latest counters, 60 s of history (rates are differences of counters), the last 300 events.
- **Snapshots are polled only while their tab is shown**: buffer pool and log every second, crash lab and
  load test every 300-500 ms while running. The tree is re-fetched only when the stream reports a split or
  merge on a page it shows (at most twice a second).
- **Visitor token in `sessionStorage`**: one per browser tab, gone with the tab. On 401 the client creates a
  new session once, retries, and tells the user their own tables are gone.
- Tabs other than the console are loaded on first use (the chart library is most of the code).
- No state library: React state plus the one store.

## Alternatives considered
| Option | Why rejected |
|---|---|
| Push every snapshot through SSE | The pool snapshot is 1,024 frames; sending it 4 times a second to every viewer, watching it or not, wastes bandwidth. |
| A stream per component | Several of the 32 server-side stream slots per visitor. |
| Token in `localStorage` | Shared by all tabs of the browser: two tabs would share one session and fight over its one-request-at-a-time lock (409). |
| Redux / Zustand | More concepts than the state needs. |

## Consequences and trade-offs
- Initial load is 157 KB of JavaScript (52 KB gzipped); charts (431 KB) load with their tab.
- If the stream drops, counters freeze and the header shows "connecting…"; `EventSource` reconnects itself.
- Polling costs a request per second per open pool tab; the API's per-visitor limit is 10/s.

## How I would explain this in an interview
Live data comes through one Server-Sent Events connection shared by the whole page; heavier snapshots are polled
only while their tab is open, and the tree refetches only when the stream says one of its pages changed.
