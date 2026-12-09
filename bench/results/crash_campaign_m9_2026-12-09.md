# Crash campaign after M9 (read-only transactions, log truncation)

Every crash test repeated at its M5 / M7 size on the M9 code (commit 5ad89e7's code; the campaign header below was
printed after the docs commit 9b622de, with only documentation changed since). Every database open now truncates
the log when nothing is running, so every iteration below also exercised truncation; the power-loss variants cut
logs by LSN (`SimulatePowerLoss`), which since M9 also refuses a durable end past the end of the file.

```
date (UTC): 2026-12-09 22:18:36 to 22:24:45
machine: shared cloud VM (KVM), 4 vCPUs Intel Xeon @ 2.30GHz, 15 GB RAM, virtio disk, Linux 6.18
compiler: g++ 13.3.0, -O3 -DNDEBUG -std=c++17 (CMake Release)
before it: the full test suite passed in Release, ASan+UBSan and TSan (262 / 262 each)

--- ./crash_test 1000 0 51 25000 4
recoveries that undid a half-finished operation (physical undo): 134
recoveries that cut off a torn log tail: 22
recovery time (ms): p50 3.199, p99 8.543, max 16.243
log scanned per recovery (KB): p50 420.6, max 2316.7
result: PASS
--- ./crash_test 1000 1 52 25000 4
recoveries that undid a half-finished operation (physical undo): 231
recoveries that cut off a torn log tail: 432
recovery time (ms): p50 3.440, p99 8.229, max 10.942
log scanned per recovery (KB): p50 459.5, max 1805.5
result: PASS
--- MINIDB_BANK_KILLS=300 ./unit_tests --gtest_filter='*BankTransfersWithLocks*'
    [bank crash test] 300 kills, 4425 transfers committed, total preserved every time
    [bank crash test, power loss] 300 kills, 4841 transfers committed, total preserved every time
--- MINIDB_TABLE_KILLS=300 ./unit_tests --gtest_filter='CrashRecoveryTest.Tables*'
    [table crash test] 300 kills, 3063 transactions committed, rows, sum and indexes consistent every time
    [table crash test, power loss] 300 kills, 3050 transactions committed, rows, sum and indexes consistent every time
--- bench/crashlab_runs.sh build <scratch> 200 1
runs: 200, verified: 200, failed: 0
transfers committed before the kill (sum of last reports): 11007
recovery ms: median 11.609, p99 19.787, max 28.027
```

## Summary
| Test | Result |
|---|---|
| Tree workload, 4 threads, `kill -9` | 1,000 / 1,000 |
| Same with simulated power loss | 1,000 / 1,000 (432 torn tails cut) |
| Bank transfers with locks | 300 / 300, and 300 / 300 with power loss |
| Tables with UNIQUE and composite indexes | 300 / 300, and 300 / 300 with power loss |
| Crash lab (worker process killed, recovered in a new process) | 200 / 200 |
