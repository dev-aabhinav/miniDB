# System design

The whole system on one page: what it must do, how the parts fit, what it can handle (measured), how it fails, and
what would change at a larger scale. Details live in [ARCHITECTURE.md](ARCHITECTURE.md) (internals),
[API.md](API.md), [BENCHMARKS.md](BENCHMARKS.md), [DEPLOYMENT.md](DEPLOYMENT.md), [RUNBOOK.md](RUNBOOK.md) and the
[ADRs](adr/).

## 1. Goals

miniDB is a relational database written from scratch in C++17, built to be understood: every layer can be watched live
in a browser.

**Functional requirements**
- SQL: CREATE TABLE / INDEX, DROP TABLE, INSERT, SELECT (WHERE, two-table JOIN, ORDER BY, LIMIT, COUNT(*)), UPDATE,
  DELETE, BEGIN / COMMIT / ROLLBACK, ANALYZE, EXPLAIN [ANALYZE].
- ACID transactions: atomic, isolated (strict two-phase locking, three isolation levels), durable once committed.
- Anyone on the internet can run SQL against shared demo data and their own scratch tables, without accounts.
- Live views of the engine: B+ tree pages, buffer pool frames, the write-ahead log, an event stream; a real crash test;
  a load test.

**Non-functional requirements**
| Requirement | How it is met | Evidence |
|---|---|---|
| A committed transaction survives `kill -9` and power loss | write-ahead log, fsync at commit, ARIES-style recovery | thousands of randomized kill and power-loss runs, all exact (BENCHMARKS) |
| Visitors cannot harm each other or the server | namespaces, read-only shared data, per-visitor and global limits | `sql_policy_test`, `server_test` |
| Responsive under load | read-only transactions skip the log; B+ tree indexes; cost-based planner | 68-77k point lookups/s, p99 < 0.2 ms with 4 threads (BENCHMARKS) |
| Small and cheap to run | ~22 MB memory, one container, free VM and static hosting | measured; ADR 0012 |
| Every claim checkable | every number from a saved run; every decision in an ADR | `bench/results/`, `docs/adr/` |

## 2. Architecture

```mermaid
flowchart TB
    B["browser"] -->|"HTTPS: static files"| V["Vercel: dashboard (React)"]
    B -->|"HTTPS: JSON + Server-Sent Events"| C["Caddy: TLS, proxy"]
    subgraph VM["Oracle Cloud VM"]
        C --> API
        subgraph P["minidb_server process"]
            API["HTTP API: visitors, limits, CORS, SSE (cpp-httplib)"]
            API --> SQL["SQL: parser, binder, planner, executors, sessions"]
            SQL --> TBL["tables, catalog, indexes"]
            TBL --> TXN["transactions, lock manager"]
            TXN --> IDX["B+ tree"]
            IDX --> BPM["buffer pool (1,024 x 4 KB)"]
            BPM --> DISK[("data file")]
            TXN --> LOG["write-ahead log"] --> WAL[("log file")]
            EV["event log (ring of 4,096)"] --> API
            CK["checkpointer"] --> BPM
        end
        API -.->|"fork + exec, SIGKILL"| W["crash-lab worker (own database)"]
    end
```

One process holds the engine and the API (ADR 0004), so the dashboard can read engine internals directly. The crash
lab kills a separate worker process, never the server (ADR 0033).

## 3. Data and storage
- **Pages:** 4 KB, each starting with the LSN of its last logged change. Data file: page *p* at offset *p* x 4096.
- **Tables:** rows in slotted pages (variable length, tombstones), a catalog stored in system tables (ADR 0026, 0027).
- **Indexes:** B+ trees over memcmp-ordered byte keys, unique or not, on any columns (ADR 0025).
- **Log:** one file of CRC-checked records; LSNs grow forever; the file restarts at quiet checkpoints (ADR 0017, 0037).
- **Buffer pool:** 1,024 frames, LRU-2 replacement, write-ahead rule enforced at the single write path (ADR 0021).

## 4. Key flows

**A read.** HTTP request -> visitor's session -> parse, bind, plan (statistics, cost model) -> executors pull rows
through an index or a scan -> no log record, no fsync (the transaction wrote nothing) -> JSON.

**A write.** Same path; the first change writes the transaction's BEGIN; each page change writes its changed byte range;
each finished row or index operation writes an OP_END for logical undo; COMMIT is fsynced before locks are released.

**A crash.** On the next start: analysis (from the last checkpoint: which transactions were running), redo (repeat
history using page LSNs), undo (roll back losers: unfinished operations physically first, then finished ones logically,
with compensation records so nothing is undone twice). A torn log tail is cut off. Then a checkpoint, which truncates
the log if nothing is running.

**Live events.** Components publish notable events (split, merge, evict, log flush, commit, deadlock...) into a ring
buffer with exact counters; each SSE viewer gets one batch every 250 ms. A slow viewer misses events (it is told how
many), never slows the engine.

**A deploy.** Push -> CI (Release, ASan+UBSan, TSan, web) -> image built for amd64 and arm64, smoke-tested, pushed ->
`deploy.sh` on the VM switches images and rolls back if the new one is not healthy (ADR 0038).

## 5. Capacity (measured on a shared 4-vCPU VM)
| Quantity | Value | Source |
|---|---|---|
| SQL point lookups, 4 threads | 67,995 - 76,805 / s, p50 45-51 µs, p99 154-180 µs | `m9_readonly_and_truncation_2026-12-09.md` |
| SQL point lookup, 1 thread, fsync off | 6.8 µs | `sql_2026-12-09.md` |
| Inserts/s with 0 / 1 / 2 indexes (fsync off) | 72k / 27k / 16k | `table_2026-12-09.md` |
| Log volume per B+ tree insert | ~7.2 KB | `recovery_2026-12-08.md` |
| Recovery time | medians 1.2-12 ms in the crash tests and crash lab; 388 ms for 71 MB of log | crash and recovery results |
| Server memory | ~22 MB peak (seeding, load test, 6 streams, crash lab) | measured in M10 |
| Disk | 11 MB data; log peaks ~385 MB during the first start, then a few bytes | `m9_readonly_and_truncation_2026-12-09.md` |

**Not measured:** HTTP requests/s through the API, write throughput with fsync under concurrency, checkpoint pause
length (BENCHMARKS.md, "What is not measured").

**Built-in limits** (ADR 0032, 0034): 200 visitors, 10 requests/s per visitor (bursts of 20), 10 new sessions per
address per minute, 5 tables x 10,000 rows per visitor, 1,000 result rows, 2 s per statement, 16 KB request bodies,
32 event streams, 48 server threads; one crash-lab run per 10 s, one load test per 30 s.

## 6. Failure modes
| Failure | What happens | Covered by |
|---|---|---|
| Process killed (`kill -9`, OOM, crash) | recovery on restart; committed data kept, uncommitted rolled back | crash tests (1,000s of runs), crash lab |
| Power loss (unsynced log bytes lost) | torn log tail detected by CRC and cut; same guarantees | power-loss simulation in the crash tests |
| Crash during recovery or rollback | compensation records: recovery restarts and never undoes twice | recovery tests |
| Crash during log truncation | atomic rename: old or new log, both valid; leftover temp file removed | `TxnLoggingTest.ACrashDuringTruncationLosesNothing` |
| Deadlock | detector picks the youngest transaction as victim; its client gets an error and retries | lock manager tests |
| Runaway query | 2 s statement deadline, result row cap | `sql_policy_test` |
| Abusive client | rate limits, session limits, body size, stream cap; block in Caddy | server tests; RUNBOOK |
| Slow event viewer | bounded ring buffer; it misses events, the engine does not wait | events tests |
| Long-open transaction | blocks log truncation until it ends; visitors' are rolled back after 60 s idle | ADR 0037 |
| Bad release | smoke test in CI; health-checked deploy with automatic rollback | `deploy.sh` test |
| VM reclaimed or lost | rebuild from scripts; demo data regenerated deterministically | DEPLOYMENT, RUNBOOK |
| Disk full | **not tested.** A failed write or fsync throws, so the statement fails and its transaction is not committed; free space and restart (RUNBOOK) | - |

## 7. Security
Visitor tokens are 128 random bits from the OS, never logged; table namespaces are random and unrelated to tokens;
shared data is read-only; every limit above applies per visitor or per address (the address comes from the proxy's
`X-Forwarded-For` entry, which a client cannot forge). The container runs as a non-root user, only Caddy is exposed,
TLS is automatic, deploy credentials are GitHub secrets with a pinned SSH host key. Not done: authentication (by design:
anonymous demo), encryption at rest, audit logging.

## 8. Limits and what would change at scale
| At 10x-100x load or data | Bottleneck (measured or known) | Change |
|---|---|---|
| More threads | one buffer pool mutex: 22.6M -> 2.25M page accesses/s from 1 to 2 threads | partitioned page table, atomic pin counts, CLOCK replacement (deferred from M3) |
| Many writers | one fsync per commit, the log mutex held during it | group commit |
| Write volume and log size | byte-range page records, ~7.2 KB per insert | per-slot (physiological) records, ~50 bytes expected (deferred from M2) |
| Never-quiet workloads | truncation needs a checkpoint with nothing running | segmented log, truncate up to the oldest active transaction |
| Larger data | single process, single disk, no free-space reuse | free-space map; partitioning; read replicas fed by log shipping |
| High availability | one VM | a standby replaying the log; failover |
| Concurrency of readers and writers | strict 2PL: readers block writers | MVCC (snapshot reads) |

## 9. Decisions
All recorded as ADRs in [docs/adr/](adr/), each with the alternatives considered and the measured consequences. The
most consequential: [0007](adr/0007-recovery-simplified-aries.md) recovery, [0008](adr/0008-concurrency-control-strict-2pl.md)
locking, [0017](adr/0017-wal-record-design.md) log records, [0029](adr/0029-cost-based-planner.md) planner,
[0032](adr/0032-visitor-sessions-and-namespaces.md) visitors, [0037](adr/0037-read-only-transactions-and-log-truncation.md)
read-only transactions and truncation, [0038](adr/0038-container-caddy-and-ssh-deploys.md) deployment.
