# Randomized crash test with 4 concurrent threads (M3)

Same kill loop as `crash_test_2026-12-08.md`, but the child runs 4 workload threads on one
B+ tree (disjoint keys, shared pages, splits and merges). A kill can leave several operations
half-done at once. Every recovery must restore, for every thread, exactly its committed
transactions, and the tree must pass CheckIntegrity(). Every other iteration waits until
the child finished a transaction before the random delay.

```
date (UTC): 2026-12-09 07:56:07
commit: 8dea37b
commands: ./build/crash_test 1000 0 41 25000 4   and   ./build/crash_test 1000 1 42 25000 4
nproc: 4
Model name:                              Intel(R) Xeon(R) Processor @ 2.30GHz
Hypervisor vendor:                       KVM
flags: -O3 -DNDEBUG -std=c++17 (CMake Release); shared cloud VM
```

## 4 threads, kill only
```
# crash_test: iterations=1000 power_loss=0 seed=41 max_delay_us=25000 threads=4 (pool 64 frames, leaf/internal max 6/6, checkpoint every 15 txns)
kills: 1000
transactions decided at the end: 16899
kills where the unacknowledged transaction had committed: 205
recoveries that rolled back losers: 941
recoveries that undid a half-finished operation (physical undo): 160
recoveries that cut off a torn log tail: 35
recovery time (ms): p50 3.257, p99 8.737, max 10.358
log scanned per recovery (KB): p50 431.9, max 1806.1
result: PASS
```

## 4 threads, kill + simulated power loss
```
# crash_test: iterations=1000 power_loss=1 seed=42 max_delay_us=25000 threads=4 (pool 64 frames, leaf/internal max 6/6, checkpoint every 15 txns)
kills: 1000
transactions decided at the end: 17602
kills where the unacknowledged transaction had committed: 13
recoveries that rolled back losers: 947
recoveries that undid a half-finished operation (physical undo): 221
recoveries that cut off a torn log tail: 433
recovery time (ms): p50 3.430, p99 8.415, max 188.868
log scanned per recovery (KB): p50 451.4, max 1936.0
result: PASS
```
