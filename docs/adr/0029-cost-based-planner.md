# 0029: A small cost-based planner with table statistics

- **Status:** Accepted
- **Date:** 2026-12-09
- **Milestone:** M6

## Context
A SELECT can be answered by a full scan or by an index range scan; a join by nested loop or index
nested loop, with either table outside. The M5 benchmark measured that an index scan wins for narrow
ranges and loses up to 3.4x for wide ones (crossover ~30% of the rows), so "use an index if one
matches" would often pick the slow plan. EXPLAIN must show and justify the choice.

## Decision
- **Statistics** per table (rows, heap pages) and column (min, max, distinct, NULLs), collected by
  ANALYZE or automatically when missing or when more than 20% of the rows changed; in memory only.
- **Selectivity**: `col = c` -> 1/distinct; integer ranges -> fraction of [min, max]; other conditions
  -> 1/3; AND multiplies, OR adds minus overlap, NOT complements.
- **Costs** (unit: one sequential page read): full scan = pages + 0.01 x rows; index range scan =
  3 + 0.18 x fetched rows (0.17 per random heap fetch + 0.01 CPU). Calibrated on `bench_sql`, which
  times the executors' own storage primitives: crossover at ~12% of the rows. A first calibration (0.08,
  crossover 30%) came from the M5 benchmark, whose full scan copied every row into a vector and so looked
  2.5x slower than the executors' streaming scan; `bench_sql` showed the planner choosing the index at
  20% where the full scan was 1.7x faster, and the constant was corrected.
- **Choices**: per table the cheapest access path, where an index is usable through equalities on its
  leading columns plus one range on the next; for joins both orders x {nested loop, index nested loop on
  an equality join column}; ORDER BY skipped when an index delivers it; LIMIT on a pipeline scales its
  cost and becomes a row budget for the scan.

## Alternatives considered
| Option | Why rejected |
|---|---|
| Rule-based ("index if the WHERE matches") | Picks the 3.4x-slower plan for wide ranges; nothing to explain in EXPLAIN. |
| Histograms / most-common values | Better estimates for skewed data; more code and storage than this scale needs. A natural next step. |
| Statistics stored in a system table | Survive restarts; but the first query after a restart re-collecting them is cheap here. |
| Dynamic programming over join orders (System R) | Needed for many tables; with at most two tables, trying both orders is the whole search. |

## Consequences and trade-offs
- Measured (`bench_sql`, after recalibration): see `bench/results/sql_2026-12-09.md` for how often the
  planner's choice was within 10% of the faster measured plan.
- Estimates assume uniform, independent columns; correlated predicates can mislead it (the classic weakness).
- Strict `<` / `>` on strings are scanned inclusively and re-checked by a filter.

## How I would explain this in an interview
The planner estimates how many rows each condition keeps from simple statistics, turns that into a cost
for each access path and join strategy, and picks the cheapest. I calibrated the one constant that
matters - the cost of a random heap fetch relative to a sequential page - on my own benchmark, then
measured that the planner picks the faster plan across selectivities from 0.1% to 100%.
