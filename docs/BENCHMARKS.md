# Benchmarks

Every number in this repository comes from a run whose date, exact command, machine and raw output are saved in
[`bench/results/`](../bench/results/). This page is the index: what was measured, how to reproduce it, what it
showed, and what has **not** been measured.

## Environment and rules

- **Machine:** a shared cloud VM (KVM), 4 vCPUs (Intel Xeon @ 2.1-2.3 GHz), 15 GB RAM, virtio disk, Linux. Not a
  dedicated machine: other tenants can disturb runs, so single runs vary (5 s load tests by about 15%). Where it
  matters, runs are repeated and the spread is reported, not just the best value.
- **Build:** CMake Release (`-O3 -DNDEBUG -std=c++17`), g++ 13.
- **fsync:** stated per benchmark. Micro-benchmarks of data structures run with fsync off (they measure CPU work);
  everything about durability, the load test and the crash tests run with fsync on.
- **Correctness first:** crash tests check every recovery exactly (committed data present, uncommitted absent,
  indexes consistent), not just "it started".
- A results file is never edited after the fact except to correct a label; when code changes, a new file is added
  and the old one is marked superseded below.

## Results

### Durability and recovery
| What | Result | File | Reproduce |
|---|---|---|---|
| Random `kill -9`, tree workload, 1 thread (with / without simulated power loss) | 1,000 / 1,000 each | `crash_test_2026-12-08.md` | `./build/crash_test 1000 [0\|1]` |
| Same, 4 threads | 1,000 / 1,000 each (after two recovery bugs found in M5 were fixed) | `crash_test_threads_m5_2026-12-09.md` | `./build/crash_test 1000 0 1 25000 4` (and `1000 1 2 25000 4`) |
| Bank transfers with locks, 4 threads, total exact after every recovery | 300 / 300, and 300 / 300 with power loss | `bank_crash_test_2026-12-09.md` | `MINIDB_BANK_KILLS=300 ./build/unit_tests --gtest_filter='*BankTransfersWithLocks*'` |
| Tables with UNIQUE and composite indexes, 4 threads | 300 / 300, and 300 / 300 with power loss | `table_crash_test_2026-12-09.md` | `MINIDB_TABLE_KILLS=300 ./build/unit_tests --gtest_filter='CrashRecoveryTest.Tables*'` |
| Crash lab: SQL transfers in a worker process, `kill -9`, recovery in a new process | 200 / 200 verified, recovery median 12.1 ms | `crashlab_runs_2026-12-09.md` | `bench/crashlab_runs.sh build /tmp 200 1` |
| All of the above again after M9 (read-only transactions, log truncation) | 1,000 / 1,000 and 1,000 / 1,000 (4 threads); 300 / 300 x 4 (bank, tables); 200 / 200 crash lab | `crash_campaign_m9_2026-12-09.md` | same commands |
| Recovery time vs log after the checkpoint (nothing flushed, 1,000-op loser) | 67.8 ms for 8.0 MB, 388.0 ms for 71.0 MB | `recovery_2026-12-08.md` | `./build/bench_recovery 1,4,16,64 3 1000` |
| Log volume per random B+ tree insert (byte-range page records) | 7,170 bytes | `recovery_2026-12-08.md` | same |

### Throughput and latency of the whole system
| What | Result | File | Reproduce |
|---|---|---|---|
| Load test, 4 threads, SQL point lookups (fsync on), **after M9** | 67,995 - 76,805 statements/s; p50 45-51 µs; p99 154-180 µs | `m9_readonly_and_truncation_2026-12-09.md` | `bench/loadtest.sh build /tmp 3` |
| Same, before M9 (every read fsynced) | 9,704 - 11,909 statements/s; p99 1.4-2.7 ms | same file; first measured in `loadtest_2026-12-09.md` (superseded) | |
| Log writes per read-only SELECT, before / after M9 | 1 fsync + 2 records / nothing | `m9_readonly_and_truncation_2026-12-09.md` | |
| First server start: log after seeding / peak during it, after M9 | 76 bytes / ~385 MB (was 1.59 GB / 1.59 GB) | same file; before: `server_startup_2026-12-09.md` (superseded for log size) | `bench/server_startup.sh build /tmp 3` |
| First server start time / later starts | 6.0-7.0 s / ~0.06 s | same | |

### Engine components
| What | Result | File |
|---|---|---|
| SQL point lookup (parse, plan, execute, autocommit; fsync off) | 6.8 µs | `sql_2026-12-09.md` |
| Planner's index-vs-scan choice within 10% of the faster measured plan | 10 / 10 after one recalibration (in-sample) | `sql_2026-12-09.md` |
| Selective join: index nested loop vs nested loop | 0.9 ms vs 737 ms | `sql_2026-12-09.md` |
| Inserts/s with 0 / 1 / 2 secondary indexes (fsync off) | 72k / 27k / 16k | `table_2026-12-09.md` |
| Point lookup: unique index vs full scan (100,000 rows) | 3.7 µs vs 24.9 ms | `table_2026-12-09.md` |
| Index scan / full scan time at 1% / 10% / 30% / 100% of rows | 0.05x / 0.38x / 1.05x / 3.4x | `table_2026-12-09.md` |
| B+ tree ops/s, 1 thread (read-heavy / mixed / write-heavy) | 1.89M / 1.62M / 1.76M | `concurrency_2026-12-09.md` |
| Same with 4 threads | 412k / 318k / 263k: **slower**, see the next row | `concurrency_2026-12-09.md` |
| Buffer pool page accesses/s, 1 -> 2 threads | 22.6M -> 2.25M (one pool mutex; ADR 0021) | `concurrency_2026-12-09.md` |
| Optimistic vs pessimistic latch crabbing, 4 threads | 1.9x / 3.8x / 2.4x faster | `concurrency_2026-12-09.md` |
| Byte keys vs int64 keys in the B+ tree, 1 thread | -10% / -7% / -27% | `tree_bytes_keys_2026-12-09.md` |
| LRU vs LRU-2 under a full scan (share of lookups needing a disk read) | LRU 50.0 / 37.9 / 21.8% vs LRU-2 31.1 / 21.6 / 10.2% (pools of 9 / 18 / 36% of the tree) | `flooding_2026-11-22.md` |

### From the original index engine (project3, before the M2 page layout change)
`lookup_2026-11-22.md`, `range_scan_2026-11-18.md`, `hash_growth_2026-11-22.md`,
`cache_misses_cachegrind_2026-11-22.md`, `flooding_2026-11-22.md`: measured with the old node capacities (leaf 255
keys instead of 254 now). Not re-run; read them as approximately valid for the current trees.

## What is not measured (yet)

- **HTTP API throughput** (requests/s through the server, JSON included). The load test measures the engine's SQL
  path only (ADR 0035).
- **Write throughput under concurrency.** Every write commit fsyncs on its own; there is no group commit.
- **Scaling with threads.** It is known to be negative for the buffer pool (one mutex, measured above); the scalable
  pool was deferred.
- **Datasets larger than memory for the SQL layer**, and anything on dedicated hardware or SSD-specific tuning.
- **Checkpoint pause length** under load (a checkpoint flushes up to 4 MB of dirty pages while holding writers off).

## Adding a result
Run the command, save a new `bench/results/<name>_<date>.md` with the date (UTC), commit, command, machine and the
raw output, then add a row here and mark anything it supersedes.
