# B+ tree throughput after the byte-key change (M5)

M5 changed the tree's keys from int64 to fixed-size byte strings compared with memcmp (ADR 0025); int64
keys are encoded to 8 bytes. Same benchmark and command as `concurrency_2026-12-09.md` (M3), to see the cost.

```
date (UTC): 2026-12-09 12:28:01
commit: 331ea2b
command: ./build/bench_concurrency 2 3 200000
4
Model name:                              Intel(R) Xeon(R) Processor @ 2.30GHz
Thread(s) per core:                      1
Core(s) per socket:                      4
Hypervisor vendor:                       KVM
L2 cache:                                8 MiB (4 instances)
L3 cache:                                504 MiB (1 instance)
flags: -O3 -DNDEBUG -std=c++17 (CMake Release); shared cloud VM, no log manager (index only)
```

## Raw output
```
# bench_concurrency: 200000 preloaded keys, 2.0 s per run, 3 reps (median ops/s; latency percentiles of the median run, 1 in 8 operations sampled), hardware threads: 4
# compiler 13.3.0, NDEBUG (Release)
| workload | latching | threads | ops/sec | speedup vs 1 thread | p50 us | p99 us | optimistic retries % of writes |
|---|---|---|---|---|---|---|---|
| read-heavy | optimistic | 1 | 1707992 | 1.00x | 0.50 | 0.98 | 0.98 |
| read-heavy | optimistic | 2 | 292144 | 0.17x | 1.07 | 37.77 | 4.04 |
| read-heavy | optimistic | 4 | 338281 | 0.20x | 1.64 | 68.25 | 3.53 |
| read-heavy | pessimistic | 1 | 1709551 | 1.00x | 0.48 | 1.23 | - |
| read-heavy | pessimistic | 2 | 267422 | 0.16x | 1.09 | 40.57 | - |
| read-heavy | pessimistic | 4 | 216015 | 0.13x | 1.77 | 112.70 | - |
| mixed | optimistic | 1 | 1499735 | 1.00x | 0.58 | 1.11 | 1.07 |
| mixed | optimistic | 2 | 224168 | 0.15x | 1.62 | 43.21 | 0.82 |
| mixed | optimistic | 4 | 284355 | 0.19x | 3.30 | 72.90 | 0.73 |
| mixed | pessimistic | 1 | 1450653 | 1.00x | 0.61 | 1.14 | - |
| mixed | pessimistic | 2 | 141420 | 0.10x | 11.09 | 50.99 | - |
| mixed | pessimistic | 4 | 85307 | 0.06x | 33.17 | 195.78 | - |
| write-heavy | optimistic | 1 | 1278158 | 1.00x | 0.64 | 1.40 | 1.28 |
| write-heavy | optimistic | 2 | 204125 | 0.16x | 1.76 | 47.46 | 0.67 |
| write-heavy | optimistic | 4 | 233303 | 0.18x | 11.11 | 83.63 | 0.73 |
| write-heavy | pessimistic | 1 | 1414546 | 1.00x | 0.62 | 1.06 | - |
| write-heavy | pessimistic | 2 | 149905 | 0.11x | 2.73 | 52.31 | - |
| write-heavy | pessimistic | 4 | 97282 | 0.07x | 20.02 | 297.44 | - |
```

## Compared with M3 (1 thread, optimistic)
| workload | M3 (int64 keys) | M5 (byte keys) | change |
|---|---|---|---|
| read-heavy | 1,892,764 | 1,707,992 | -10% |
| mixed | 1,620,583 | 1,499,735 | -7% |
| write-heavy | 1,759,924 | 1,278,158 | -27% |

Single runs (median of 3) on a shared VM: differences under ~10% are within run-to-run noise here; the
write-heavy drop is larger than that. Likely causes: memcmp through a function call instead of one integer
compare, memmove of computed sizes instead of fixed-size copies, and splits copying keys into
std::string temporaries. Not optimized in M5 (readability first); noted for the M9 performance work.
