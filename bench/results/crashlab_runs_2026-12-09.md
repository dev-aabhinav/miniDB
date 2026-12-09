# Crash lab: 200 real kills and recoveries (M7)

What `POST /api/crashlab/run` does, repeated without the server: a fresh lab database per run; the worker
(`minidb_crashlab work`, 4 SQL sessions doing BEGIN / UPDATE / UPDATE / COMMIT transfers between 20
accounts of 1,000, fsync on) runs until it has committed transfers, then a random 300-1,500 ms more; then
`kill -9`; then `minidb_crashlab recover` in a new process opens the database (ARIES recovery) and checks
that the total is exactly 20,000, there are 20 rows, and the table and its UNIQUE index agree.

```
date (UTC): 2026-12-09 17:32:09
commit: 59e858c
command: bench/crashlab_runs.sh build <scratch dir> 200 1
machine: shared cloud VM (KVM), 4 vCPUs Intel Xeon @ 2.30GHz, 15 GB RAM, virtio disk, Linux 6.18
compiler: g++ 13.3.0, -O3 -DNDEBUG -std=c++17 (CMake Release); nothing else running

runs: 200, verified: 200, failed: 0
transfers committed before the kill (sum of last reports): 11019
recovery ms: median 12.094, p99 19.399, max 21.973

real	3m28.335s
```

## Reading it
- **200 / 200** recoveries left the money exactly conserved and the index consistent with the table.
- The total proves **atomicity** (no half transfer survived). It cannot prove that no committed transfer was
  lost (a lost transfer also conserves the total); the engine's crash tests (M2-M5) check durability with
  acknowledged-commit records.
- Recovery takes ~12 ms (median) here because each run's database is small and fresh.
- "committed before the kill" is the worker's last progress line (printed every 50 ms), so a few more
  transfers may have committed after it.
