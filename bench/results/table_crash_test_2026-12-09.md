# Tables with indexes under kill -9 (M5)

`CrashRecoveryTest.TablesWithIndexesSurviveKills` / `...AndPowerLoss`: table orders(id, customer, amount),
UNIQUE index on id, index on (customer, amount), 40 rows. Four threads move amounts between rows (delete two,
insert two with the same sum) at READ COMMITTED through the index, with duplicate-id attempts, rollbacks and
deadlock retries. After every crash and recovery: row count, sum and heap/index consistency must be exact.

```
date (UTC): 2026-12-09 12:28:01
commit: 331ea2b
command: MINIDB_TABLE_KILLS=300 ./build/unit_tests --gtest_filter='CrashRecoveryTest.Tables*'
4
Model name:                              Intel(R) Xeon(R) Processor @ 2.30GHz
Thread(s) per core:                      1
Core(s) per socket:                      4
Hypervisor vendor:                       KVM
L2 cache:                                8 MiB (4 instances)
L3 cache:                                504 MiB (1 instance)
flags: -O3 -DNDEBUG -std=c++17 (CMake Release); shared cloud VM
```

## Raw output
```
    [table crash test] 300 kills, 3163 transactions committed, rows, sum and indexes consistent every time
[       OK ] CrashRecoveryTest.TablesWithIndexesSurviveKills (80750 ms)
    [table crash test, power loss] 300 kills, 3256 transactions committed, rows, sum and indexes consistent every time
[       OK ] CrashRecoveryTest.TablesWithIndexesSurviveKillsAndPowerLoss (83376 ms)
[  PASSED  ] 2 tests.
```
