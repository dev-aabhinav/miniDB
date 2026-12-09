# Architecture Decision Records

| # | Decision | Status |
|---|---|---|
| [0001](0001-record-architecture-decisions.md) | Record decisions as ADRs | Accepted |
| [0002](0002-engine-language-cpp17.md) | Engine language: C++17 | Accepted |
| [0003](0003-build-cmake-googletest-sanitizers.md) | CMake + GoogleTest + ASan/UBSan/TSan | Accepted |
| [0004](0004-http-server-cpp-httplib.md) | HTTP server: cpp-httplib, in-process | Accepted |
| [0005](0005-live-updates-sse.md) | Live updates: Server-Sent Events | Accepted |
| [0006](0006-sql-parser-recursive-descent.md) | Hand-written recursive-descent SQL parser | Accepted |
| [0007](0007-recovery-simplified-aries.md) | WAL + simplified ARIES recovery | Accepted (built in M2) |
| [0008](0008-concurrency-control-strict-2pl.md) | Strict 2PL + deadlock detection | Accepted (built in M4) |
| [0009](0009-frontend-react-typescript-vite.md) | Frontend: React + TypeScript + Vite | Accepted |
| [0010](0010-tree-drawing-d3.md) | Tree drawing: d3-hierarchy + React SVG | Accepted |
| [0011](0011-charts-recharts.md) | Charts: Recharts | Accepted |
| [0012](0012-backend-hosting.md) | Backend hosting: Oracle Cloud Always Free VM | Accepted (M10) |
| [0013](0013-frontend-hosting-vercel.md) | Frontend hosting: Vercel | Accepted |
| [0014](0014-ci-github-actions.md) | CI/CD: GitHub Actions | Accepted |
| [0015](0015-process-supervision.md) | In-container supervisor for the crash demo | Superseded by 0033 |
| [0016](0016-port-existing-engine-and-repo-layout.md) | Port engine as-is; monorepo layout | Accepted |
| [0017](0017-wal-record-design.md) | Log records: byte-range redo, logical undo of finished operations | Accepted |
| [0018](0018-page-lsn-in-every-page.md) | 8-byte page LSN at the start of every page | Accepted |
| [0019](0019-sharp-checkpoints-and-master-record.md) | Sharp checkpoints + atomic master record | Accepted |
| [0020](0020-crash-testing-with-fork-and-sigkill.md) | Crash testing with fork + SIGKILL + simulated power loss | Accepted |
| [0021](0021-buffer-pool-mutex-and-page-latches.md) | One buffer pool mutex + a reader-writer latch per page | Accepted (measured bottleneck) |
| [0022](0022-btree-latch-crabbing.md) | B+ tree latch crabbing, optimistic first | Accepted |
| [0023](0023-hash-table-concurrency.md) | Hash table: directory latch + bucket latches | Accepted |
| [0024](0024-lock-granularity-and-isolation-levels.md) | Lock granularity, protocol, isolation levels | Accepted |
| [0025](0025-index-keys-as-memcmp-ordered-bytes.md) | Index keys: fixed-size memcmp-ordered bytes | Accepted |
| [0026](0026-table-heap-slotted-pages-and-tombstones.md) | Table heap: slotted pages, tombstones, undo by RID | Accepted |
| [0027](0027-catalog-in-system-tables.md) | Catalog in system tables; DDL in its own transaction | Accepted |
| [0028](0028-table-locking-and-unique-keys.md) | Table locking and unique-key locks | Accepted |
| [0029](0029-cost-based-planner.md) | A small cost-based planner with table statistics | Accepted |
| [0030](0030-volcano-executors-and-dml.md) | Volcano executors; DML finds rows first, then changes them under locks | Accepted |
| [0031](0031-sql-sessions-and-transactions.md) | SQL sessions: autocommit, explicit transactions, errors roll back | Accepted |
| [0032](0032-visitor-sessions-and-namespaces.md) | Visitors: shared read-only tables plus a private scratch namespace | Accepted |
| [0033](0033-crash-lab-worker-process.md) | The crash lab kills a separate worker process, not the server | Accepted |
| [0034](0034-api-conventions.md) | API conventions: SQL errors are results, batched events, small limits | Accepted |
| [0035](0035-load-test-in-the-server.md) | The load test runs inside the server, bounded | Accepted |
| [0036](0036-dashboard-data-flow.md) | Dashboard data flow: one event stream, polled snapshots, a token per tab | Accepted |
| [0037](0037-read-only-transactions-and-log-truncation.md) | Read-only transactions write nothing; the log restarts at quiet checkpoints | Accepted |
| [0038](0038-container-caddy-and-ssh-deploys.md) | One container behind Caddy on a VM; images from CI, deployed over SSH with rollback | Accepted |

New ADR: copy [`0000-template.md`](0000-template.md) to the next number.
