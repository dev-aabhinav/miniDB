# 0032: Visitors: shared read-only tables plus a private scratch namespace

- **Status:** Accepted
- **Date:** 2026-12-09
- **Milestone:** M7

## Context
The public demo lets anyone type SQL into one live database. Visitors must be able to try writes
(INSERT, UPDATE, transactions, CREATE INDEX), must not damage what others see, and must not be able
to exhaust the server. Owner's choice: "shared read-only + own scratch tables".

## Decision
- `POST /api/session` creates a **visitor**: a random 128-bit token (from `std::random_device`), one
  SQL `Session`, and a table prefix `v_<8 hex>_`.
- A `SessionPolicy` on the session does the namespacing **in the SQL layer**: a table name is looked up
  as `<prefix>name` first, then as a shared table. CREATE / DROP / ANALYZE always act on the prefixed
  name; INSERT / UPDATE / DELETE on a shared table are refused. Results show names without the prefix.
- Limits per visitor: 5 tables, 10,000 rows per table, 1,000 result rows (`truncated` flag), a 2 s
  statement timeout (a thread-local deadline checked by executors and DML loops), one request at a time,
  a token bucket of 10 requests/s with bursts of 20.
- Limits per server: 200 visitors, 10 new sessions per IP per minute.
- A sweeper thread (every 5 s) rolls back transactions idle for 60 s and removes visitors idle for
  30 min, dropping their tables. At startup every `v_` table left from the previous run is dropped.

## Alternatives considered
| Option | Why rejected |
|---|---|
| One database file per visitor | Real isolation, but hundreds of files, buffer pools and logs; the dashboard could no longer show one shared engine reacting to everyone. |
| Everyone writes to the same tables | Simplest, but one `DELETE FROM users` ruins the demo for everybody. |
| Read-only SQL only | Safe, but hides the interesting parts: locks, transactions, splits, the log. |
| Reset the shared data on a timer | Visitors would still see each other's half-finished changes and lose their own. |
| Accounts and passwords | Friction for a demo, and personal data to protect. |

## Consequences and trade-offs
- Namespacing is a naming rule, not a security boundary in the storage layer: a bug in name resolution
  could expose another visitor's table. Tests check isolation over HTTP (`VisitorsAreIsolatedOverHttp`).
- Visitors share the buffer pool, log and lock manager: a heavy visitor slows others (bounded by the
  limits above). Locks are per table, so visitors never block each other on their own tables, and reads
  of shared tables only take S locks.
- Scratch data is temporary by design: lost after 30 idle minutes or a restart.
- Dropped tables' pages are not reused yet (the catalog keeps a graveyard so in-flight readers stay safe).
  Disk grows with visitor activity until a restart; free-page reuse is future work.

## How I would explain this in an interview
Every visitor reads the same shared tables but writes only into their own namespace, which the SQL
layer implements by prefixing table names. Rate limits, row and table caps, a statement timeout and an
idle sweeper keep one visitor from hurting the rest, and nothing a visitor creates outlives a restart.
