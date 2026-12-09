# M9: read-only transactions and log truncation, before and after

Same machine, same day, same scripts; "before" is the code before M9, "after" the code with both changes.

```
machine: shared cloud VM (KVM), 4 vCPUs Intel Xeon @ 2.30GHz, 15 GB RAM, virtio disk, Linux 6.18
compiler: g++ 13.3.0, -O3 -DNDEBUG -std=c++17 (CMake Release); nothing else running
```

## 1. Log writes caused by read-only statements

20 autocommit `SELECT name FROM users WHERE id = k` through the API; the log's counters from `/api/metrics`
before and after.

| | fsyncs | log records | log bytes |
|---|---|---|---|
| before (measured during M8 on the same engine code as 63130fb; see loadtest_2026-12-09.md) | +20 | +40 | +1,600 |
| after (5ad89e7, 2026-12-09 22:10 UTC) | **+0** | **+0** | **+0** |

## 2. Load test (bench/loadtest.sh build <scratch> 3)

4 threads with their own SQL sessions, 5 s per run, through `POST /api/loadtest`.

```
before: date (UTC) 2026-12-09 21:45:37, commit 63130fb
read  run 1: 54805 statements in 5.00 s = 10960/s, p50 125 us, p99 2670 us, max 17223 us, inserts 0, errors 0, pool hit rate 86.45%
read  run 2: 59552 statements in 5.00 s = 11909/s, p50 243 us, p99 1421 us, max 125917 us, inserts 0, errors 0, pool hit rate 100.00%
read  run 3: 48526 statements in 5.00 s = 9704/s, p50 144 us, p99 2616 us, max 13524 us, inserts 0, errors 0, pool hit rate 100.00%
mixed run 4: 59680 statements in 5.00 s = 11935/s, p50 252 us, p99 1509 us, max 15136 us, inserts 1000, errors 0, pool hit rate 100.00%
mixed run 5: 55006 statements in 5.00 s = 10996/s, p50 219 us, p99 2071 us, max 21438 us, inserts 1000, errors 0, pool hit rate 100.00%
mixed run 6: 59593 statements in 5.00 s = 11918/s, p50 259 us, p99 1534 us, max 15115 us, inserts 1000, errors 0, pool hit rate 100.00%

after: date (UTC) 2026-12-09 22:11:26, code of 5ad89e7
read  run 1: 384129 statements in 5.00 s = 76805/s, p50 45 us, p99 154 us, max 14612 us, inserts 0, errors 0, pool hit rate 99.24%
read  run 2: 360330 statements in 5.00 s = 72059/s, p50 48 us, p99 163 us, max 5533 us, inserts 0, errors 0, pool hit rate 100.00%
read  run 3: 340006 statements in 5.00 s = 67995/s, p50 51 us, p99 180 us, max 16494 us, inserts 0, errors 0, pool hit rate 100.00%
mixed run 4: 471195 statements in 5.00 s = 94231/s, p50 35 us, p99 130 us, max 12203 us, inserts 1000, errors 0, pool hit rate 100.00%
mixed run 5: 325027 statements in 5.00 s = 65000/s, p50 49 us, p99 217 us, max 6232 us, inserts 1000, errors 0, pool hit rate 100.00%
mixed run 6: 450929 statements in 5.00 s = 90176/s, p50 36 us, p99 141 us, max 5682 us, inserts 1000, errors 0, pool hit rate 100.00%
```

| read workload, 3 runs | before | after | change |
|---|---|---|---|
| statements/s | 9,704 - 11,909 | 67,995 - 76,805 | about 6.5x |
| median latency | 125 - 243 µs | 45 - 51 µs | about 3-5x lower |
| p99 latency | 1.4 - 2.7 ms | 154 - 180 µs | about 10-15x lower |

Every read used to wait for an fsync; now reads touch the disk only on a buffer pool miss. **mixed** is still
mostly reads (its 1,000 inserts are spent early in each run), so its spread (65,000 - 94,000/s) says little about
writes; writes still fsync once per commit (group commit was not in M9's scope).

## 3. First server start: log size (bench/server_startup.sh build <scratch> 3)

```
before (2026-12-09 17:21 UTC, commit 976b78d; see server_startup_2026-12-09.md):
  log after seeding 1,589,389,756 bytes (never truncated: the peak IS the final size)
after (2026-12-09 22:11 UTC, code of 5ad89e7):
run 1: first start 7.04 s, data file 11186176 bytes, log 76 bytes (peak during the first start 387338302), second start 0.011 s
run 2: first start 6.25 s, data file 11186176 bytes, log 76 bytes (peak during the first start 384455526), second start 0.064 s
run 3: first start 6.04 s, data file 11186176 bytes, log 76 bytes (peak during the first start 385480397), second start 0.064 s
```

| | before | after |
|---|---|---|
| log after the first start | 1.59 GB | **76 bytes** (one checkpoint record) |
| peak log size during the first start (sampled every 50 ms) | 1.59 GB | **~385 MB** |
| first start | 5.6 - 6.4 s | 6.0 - 7.0 s (the extra checkpoints) |

The remaining peak is building one index over 50,000 rows: a single transaction, so its log cannot be truncated
until it commits, at about 7 KB per index insert (byte-range page records, ADR 0017). Smaller log records would
shrink it; they were left out of M9.
