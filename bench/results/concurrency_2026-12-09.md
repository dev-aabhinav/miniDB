# Concurrency: B+ tree throughput at 1/2/4 threads, and the buffer pool under contention (M3)

```
date (UTC): 2026-12-09 07:17:12
commands: ./build/bench_pool_contention 1 3   and   ./build/bench_concurrency 2 3 200000
nproc: 4
Model name:                              Intel(R) Xeon(R) Processor @ 2.30GHz
Thread(s) per core:                      1
Core(s) per socket:                      4
Hypervisor vendor:                       KVM
L2 cache:                                8 MiB (4 instances)
L3 cache:                                504 MiB (1 instance)
               total        used        free      shared  buff/cache   available
Mem:            15Gi       536Mi        14Gi        14Mi       569Mi        15Gi
flags: -O3 -DNDEBUG -std=c++17 (CMake Release)
environment: shared cloud VM (4 vCPUs), not a dedicated machine; no log manager (index only)
```

## Buffer pool alone
```
# bench_pool_contention: 1.0 s per run, 3 reps (median), hardware threads: 4
| workload | threads | page accesses/sec | vs 1 thread |
|---|---|---|---|
| fetch+unpin, random page | 1 | 22576510 | 1.00x |
| fetch+unpin, random page | 2 | 2253246 | 0.10x |
| fetch+unpin, random page | 4 | 1988044 | 0.09x |
| read latch, same page | 1 | 17090259 | 1.00x |
| read latch, same page | 2 | 4789774 | 0.28x |
| read latch, same page | 4 | 5184657 | 0.30x |
```

## B+ tree
```
# bench_concurrency: 200000 preloaded keys, 2.0 s per run, 3 reps (median ops/s; latency percentiles of the median run, 1 in 8 operations sampled), hardware threads: 4
# compiler 13.3.0, NDEBUG (Release)
| workload | latching | threads | ops/sec | speedup vs 1 thread | p50 us | p99 us | optimistic retries % of writes |
|---|---|---|---|---|---|---|---|
| read-heavy | optimistic | 1 | 1892764 | 1.00x | 0.45 | 0.85 | 0.93 |
| read-heavy | optimistic | 2 | 357995 | 0.19x | 1.03 | 39.02 | 3.32 |
| read-heavy | optimistic | 4 | 412254 | 0.22x | 0.97 | 73.14 | 2.93 |
| read-heavy | pessimistic | 1 | 1726601 | 1.00x | 0.46 | 1.09 | - |
| read-heavy | pessimistic | 2 | 292901 | 0.17x | 0.86 | 42.82 | - |
| read-heavy | pessimistic | 4 | 212617 | 0.12x | 1.53 | 116.51 | - |
| mixed | optimistic | 1 | 1620583 | 1.00x | 0.54 | 1.07 | 1.24 |
| mixed | optimistic | 2 | 233046 | 0.14x | 1.49 | 43.22 | 0.77 |
| mixed | optimistic | 4 | 318369 | 0.20x | 2.63 | 68.57 | 0.72 |
| mixed | pessimistic | 1 | 1705768 | 1.00x | 0.52 | 0.85 | - |
| mixed | pessimistic | 2 | 154847 | 0.09x | 3.26 | 49.69 | - |
| mixed | pessimistic | 4 | 83526 | 0.05x | 37.46 | 198.36 | - |
| write-heavy | optimistic | 1 | 1759924 | 1.00x | 0.51 | 1.03 | 1.24 |
| write-heavy | optimistic | 2 | 237280 | 0.13x | 1.41 | 38.39 | 0.64 |
| write-heavy | optimistic | 4 | 262682 | 0.15x | 5.04 | 76.37 | 0.64 |
| write-heavy | pessimistic | 1 | 1464499 | 1.00x | 0.59 | 1.17 | - |
| write-heavy | pessimistic | 2 | 159259 | 0.11x | 2.02 | 52.86 | - |
| write-heavy | pessimistic | 4 | 110617 | 0.08x | 14.62 | 264.85 | - |
```
