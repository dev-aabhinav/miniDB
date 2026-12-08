# Randomized crash test (M2)

A child process runs a deterministic stream of transactions (inserts/removes, 20% aborts,
checkpoint every 15 transactions) on the same database files and is killed with SIGKILL
after a random 0-25 ms, then the next child continues on the crashed files (running recovery,
which can itself be killed). After every kill a copy is recovered and checked: contents must
equal the committed transactions exactly and the B+ tree must pass CheckIntegrity().
Power-loss mode also cuts the log at a random point between the last fsync and the end of the
file. Not simulated: loss or reordering of unsynced DATA-file writes, torn data pages.

```
date (UTC): 2026-12-08 21:57:47
commands: ./build/crash_test 1000 0 1   and   ./build/crash_test 1000 1 2
nproc: 4
Model name:                              Intel(R) Xeon(R) Processor @ 2.30GHz
Hypervisor vendor:                       KVM
flags: -O3 -DNDEBUG -std=c++17 (CMake Release); shared cloud VM
recovery time = RecoveryStats::total_ms of the verification recovery (on an fsynced copy)
```

## Kill only
```
# crash_test: iterations=1000 power_loss=0 seed=1 max_delay_us=25000 (pool 16 frames, leaf/internal max 6/6, checkpoint every 15 txns)
kills: 1000
transactions decided at the end: 8895
kills where the unacknowledged transaction had committed: 61
recoveries that rolled back losers: 829
recoveries that undid a half-finished operation (physical undo): 43
recoveries that cut off a torn log tail: 10
recovery time (ms): p50 1.147, p99 3.202, max 6.585
log scanned per recovery (KB): p50 143.6, max 646.7
result: PASS
```

## Kill + simulated power loss
```
# crash_test: iterations=1000 power_loss=1 seed=2 max_delay_us=25000 (pool 16 frames, leaf/internal max 6/6, checkpoint every 15 txns)
kills: 1000
transactions decided at the end: 8757
kills where the unacknowledged transaction had committed: 1
recoveries that rolled back losers: 874
recoveries that undid a half-finished operation (physical undo): 145
recoveries that cut off a torn log tail: 744
recovery time (ms): p50 1.319, p99 3.925, max 79.139
log scanned per recovery (KB): p50 140.5, max 885.7
result: PASS
```
