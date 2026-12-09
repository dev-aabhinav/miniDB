# 0034: API conventions: SQL errors are results, batched events, small fixed limits

- **Status:** Accepted
- **Date:** 2026-12-09
- **Milestone:** M7

## Context
The API (ADR 0004) serves a dashboard over the public internet. It needs predictable error handling,
an event stream that a browser can keep up with, and limits that keep the process healthy.

## Decision
- **SQL failures are HTTP 200** with `"ok": false` and an error (with line and column for syntax errors).
  4xx/5xx mean the *request* failed (no token, too large, too many); the query itself ran or was refused.
- **Plain-text query bodies.** `POST /api/query` takes the SQL as the body, so no JSON parser is needed
  on the server; responses are produced by a small `JsonWriter` (escaping, invalid UTF-8 replaced,
  SQL integer values beyond ±2^53 sent as strings).
- **Events are batched per viewer**: every 250 ms one SSE message carries all new events (at most 200)
  plus all counters. Events live in a 4,096-entry ring buffer; a slow viewer is told how many it `missed`.
- **Limits:** 16 KB bodies, 32 event streams, 48 server threads, per-visitor limits from ADR 0032.
  Malformed numeric parameters get 400.
- CORS allows one configured origin (the dashboard), with `X-Visitor-Token` as the only custom header.

## Alternatives considered
| Option | Why rejected |
|---|---|
| SQL errors as HTTP 400 | Mixes "your SQL is wrong" with "your request is malformed"; the console would need to read error bodies for both. |
| JSON request bodies (`{"sql": ...}`) | Needs a JSON parser in C++ (a dependency or more code) for one string field. |
| One SSE message per event | A B+ tree build makes thousands of events per second; the browser would spend its time parsing. |
| An unbounded event queue per viewer | A stalled viewer would grow memory forever; the ring buffer bounds it and reports the loss. |

## Consequences and trade-offs
- Counters are always exact; individual events can be missed under bursts, which the UI must accept.
- The JSON writer is hand-written (170 lines) and tested; there is no JSON reader at all.
- 48 threads with 32 streams leaves 16 threads for ordinary requests. Enough for a demo; measured
  throughput is future work (M9).

## How I would explain this in an interview
HTTP status codes describe the request, not the SQL: a syntax error is a successful request with an
error result. Live events are batched four times a second from a bounded ring buffer, so a burst of
splits cannot flood the browser or grow memory, and counters stay exact even when events are dropped.
