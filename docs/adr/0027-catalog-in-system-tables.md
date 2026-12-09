# 0027: Catalog in system tables; DDL in its own transaction

- **Status:** Accepted
- **Date:** 2026-12-09
- **Milestone:** M5

## Context
The engine must remember which tables and indexes exist, their schemas and where their pages start,
across restarts and crashes, and change that safely while other transactions run.

## Decision
- **Page 0** of every database is a header: a magic string and the first pages of three **system
  tables** (`mdb_tables`, `mdb_columns`, `mdb_indexes`), which are ordinary table heaps. The catalog is
  therefore logged and recovered like any data. It is created ("bootstrapped") when a new database is opened.
- At open, the catalog is read into memory (`TableInfo` / `IndexInfo`).
- **DDL runs in its own transaction and commits before returning** (like MySQL's implicit commit), one
  DDL at a time.
- `CREATE INDEX` takes an **exclusive lock on the table** (waiting for every running transaction that
  uses it), builds the index from the current rows, and **publishes it in memory before committing**.
  Writers lock the table before reading its index list, so every writer after the build maintains the index.

## Alternatives considered
| Option | Why rejected |
|---|---|
| Catalog in a separate file (JSON) | Not covered by the WAL: a crash between a data change and a catalog write would leave them inconsistent. |
| Schema text in one row (`"id INTEGER, ..."`) | Long schemas exceed a VARCHAR limit; one row per column (like Postgres's pg_attribute) has no such limit. |
| Transactional DDL mixed with DML (Postgres) | Needs the in-memory catalog to follow each transaction's commit/abort; implicit commit keeps it simple. |
| Online index build without blocking writers | Needs change capture during the build; blocking the table for the build is simple and correct. |

## Consequences and trade-offs
- The catalog is crash-safe for free; a failed DDL (e.g. a UNIQUE index over duplicates) leaves no trace.
- CREATE INDEX blocks writers of that table for the duration of the build.
- Tables and indexes cannot be dropped in M5.

## How I would explain this in an interview
The catalog is stored in the database itself, as system tables reachable from a header in page 0, so the
write-ahead log protects it like any other data. DDL commits on its own, and CREATE INDEX holds an
exclusive table lock while it builds and publishes the index, so no writer can miss it.
