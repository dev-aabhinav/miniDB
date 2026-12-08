# miniDB

A small relational database built from scratch in C++17, with a live web dashboard that shows its
internals: pages moving through the buffer pool, B+ tree splits, the write-ahead log, crash recovery.

> **Status: M1 of 11.** The storage engine (pages, disk manager, buffer pool with LRU and LRU-2,
> disk-backed B+ tree, extendible hashing) is built and tested. WAL and recovery, concurrency,
> transactions, tables, SQL, the API, the dashboard and deployment are in progress.
> Live demo: not deployed yet.

## Features

| Area | Status |
|---|---|
| 4 KB pages, DiskManager (`pread`/`pwrite`/`fsync`) | done |
| Buffer pool with pin counts, dirty pages, LRU and LRU-2 replacement | done |
| Disk-backed B+ tree (search, insert/split, delete/merge, range scans) | done |
| Extendible hash index | done |
| Write-ahead log, checkpoints, ARIES-style crash recovery | planned (M2) |
| Thread-safe buffer pool, page latches, B+ tree latch crabbing | planned (M3) |
| Transactions with strict 2PL and deadlock detection | planned (M4) |
| Slotted-page tables, catalog, secondary indexes | planned (M5) |
| Mini SQL with `EXPLAIN` | planned (M6) |
| HTTP API + live event stream | planned (M7) |
| Web dashboard (query console, tree view, buffer pool, crash test, performance) | planned (M8) |

## Quick start (local)

Requirements: a C++17 compiler (GCC 11+ or Clang 14+), CMake 3.16+, Ninja (optional).
GoogleTest is used from the system if installed, otherwise downloaded at configure time.

```bash
git clone https://github.com/dev-aabhinav/miniDB && cd miniDB
cmake -B build -G Ninja
cmake --build build
ctest --test-dir build
```

Sanitizer builds:

```bash
cmake -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DENABLE_SANITIZERS=ON -DMINIDB_BUILD_BENCH=OFF && cmake --build build-asan && ctest --test-dir build-asan
cmake -B build-tsan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DENABLE_TSAN=ON -DMINIDB_BUILD_BENCH=OFF && cmake --build build-tsan && ctest --test-dir build-tsan
```

Docker: not available yet (M10).

## Architecture

```mermaid
flowchart TD
    WEB["Web dashboard"] --> API["HTTP API + SSE"] --> SQL["SQL layer"] --> TBL["Tables + catalog"]
    TBL --> TXN["Transactions / locks"] --> IDX["B+ tree / hash index"] --> BPM["Buffer pool"] --> DM["Disk manager"]
    BPM --> WAL["Write-ahead log"]
```

Details: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md). Design decisions: [docs/adr/](docs/adr/).

## Benchmarks

Benchmarks for the full database (SQL, concurrency, WAL) are not measured yet.
Results carried over from the original index engine, with date, command and machine specs, are in
[`bench/results/`](bench/results/). All were run on a shared 4-vCPU cloud VM, not a dedicated machine.

## Repository map

```
engine/   storage engine library (include/minidb, src), unit tests, tools
bench/    benchmark programs and saved results (bench/results/)
server/   HTTP API (M7)
web/      React dashboard (M8)
deploy/   Dockerfile, supervisor, hosting config (M10)
docs/     ARCHITECTURE.md, ADRs, and (later) API, BENCHMARKS, DEPLOYMENT, RUNBOOK, SYSTEM_DESIGN
```

## License

MIT, see [LICENSE](LICENSE).
