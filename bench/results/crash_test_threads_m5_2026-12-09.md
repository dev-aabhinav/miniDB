# Randomized crash tests with 4 threads, after the M5 recovery fixes

Same programs and settings as `crash_test_threads_2026-12-09.md` (M3), re-run on the M5 code. In M5,
stress testing (6 processes in parallel, ~1,500 runs of the 4-thread tests) found two rare recovery
bugs in exactly this scenario, which those M3 runs had not hit:

1. the log found at open was treated as durable without an fsync (`log_manager.cpp`, power loss only);
2. recovery undid one loser's unfinished operation after another loser's later operations had been
   undone logically, overwriting their changes (`recovery_manager.cpp`, with or without power loss).

Both are fixed with deterministic regression tests (`RecoveryTest.LogFoundAtOpen...`,
`RecoveryTest.UnfinishedOperationsAreUndoneBeforeLogicalUndo`). A third failure was a modelling error
in the test (a second simulated power cut could remove bytes the first one kept), also fixed.

Rate before the fixes, same stress conditions: 5 failures in ~240 runs of the power-loss test, 3 in 360
runs of the two 4-thread tests. After the fixes: 0 failures in 1,920 runs of all eight crash tests
(240 each, 6 processes in parallel), and the runs below.

```
date (UTC): 2026-12-09 12:28:01
commit: 331ea2b
commands: ./build/crash_test 1000 0 1 25000 4   and   ./build/crash_test 1000 1 2 25000 4
4
Model name:                              Intel(R) Xeon(R) Processor @ 2.30GHz
Thread(s) per core:                      1
Core(s) per socket:                      4
Hypervisor vendor:                       KVM
L2 cache:                                8 MiB (4 instances)
L3 cache:                                504 MiB (1 instance)
flags: -O3 -DNDEBUG -std=c++17 (CMake Release); shared cloud VM
```

## 4 threads, kill only
```
# crash_test: iterations=1000 power_loss=0 seed=1 max_delay_us=25000 threads=4 (pool 64 frames, leaf/internal max 6/6, checkpoint every 15 txns)
kills: 1000
transactions decided at the end: 16311
kills where the unacknowledged transaction had committed: 184
recoveries that rolled back losers: 944
recoveries that undid a half-finished operation (physical undo): 148
recoveries that cut off a torn log tail: 18
recovery time (ms): p50 3.577, p99 8.291, max 13.410
log scanned per recovery (KB): p50 460.9, max 1609.8
result: PASS
```

## 4 threads, kill + simulated power loss
```
# crash_test: iterations=1000 power_loss=1 seed=2 max_delay_us=25000 threads=4 (pool 64 frames, leaf/internal max 6/6, checkpoint every 15 txns)
kills: 1000
transactions decided at the end: 16123
kills where the unacknowledged transaction had committed: 14
recoveries that rolled back losers: 946
recoveries that undid a half-finished operation (physical undo): 253
recoveries that cut off a torn log tail: 489
recovery time (ms): p50 3.601, p99 11.019, max 218.236
log scanned per recovery (KB): p50 457.1, max 2024.2
result: PASS
```

Wall time: 8 min 23 s and 8 min 17 s (most of it the parent copying and fsyncing files).
