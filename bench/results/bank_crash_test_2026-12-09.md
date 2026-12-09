# Bank transfers with locks + random kills (M4)

20 accounts x 1,000. Four threads move random amounts between accounts in SERIALIZABLE
transactions through TransactionalTree (strict 2PL, deadlock detection every 5 ms, deadlock
victims retry, 1 in 8 transfers is aborted on purpose). The child is killed with SIGKILL at a
random time (every other iteration only after at least one transfer committed); the power-loss
run also cuts the log at a random point after the last fsync. After every kill a copy is recovered
and must show exactly 20,000 in total, no negative balance, and a valid B+ tree.

```
date (UTC): 2026-12-09 08:40:30
commit: 1d5e3ed
command: MINIDB_BANK_KILLS=300 ./build/unit_tests --gtest_filter='*BankTransfersWithLocks*'
nproc: 4
Model name:                              Intel(R) Xeon(R) Processor @ 2.30GHz
Hypervisor vendor:                       KVM
flags: -O3 -DNDEBUG -std=c++17 (CMake Release); shared cloud VM
```

```
    [bank crash test] 300 kills, 4421 transfers committed, total preserved every time
[       OK ] CrashRecoveryTest.BankTransfersWithLocksSurviveKills (31347 ms)
    [bank crash test, power loss] 300 kills, 5037 transfers committed, total preserved every time
[       OK ] CrashRecoveryTest.BankTransfersWithLocksSurviveKillsAndPowerLoss (35249 ms)
[  PASSED  ] 2 tests.
```
