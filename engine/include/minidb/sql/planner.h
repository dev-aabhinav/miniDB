#pragma once

// Query planner (M6): chooses how to run a SELECT (and how DELETE / UPDATE
// find their rows), using table statistics and a small cost model.
//
// Cost units: reading one heap page sequentially = 1.0.
//   full scan        = pages + rows * 0.01              (CPU per row)
//   index range scan = 3 + fetched rows * (0.17 + 0.01) (descend the tree, then one
//                                                         random heap fetch + CPU per row)
// 0.17 is calibrated on bench_sql, which times the two storage primitives
// the executors use (IndexScanEach, ScanEach) on 100,000 rows in 1,247
// pages: the full scan took ~10.7 ms (2,247 units, so 1 unit ~ 4.8 us) and
// an index scan ~0.88 us per row (0.18 units). Crossover: ~12% of the rows.
// (A first calibration, 0.08, came from the M5 table benchmark, whose full
// scan copied every row into a vector and so looked 2.5x slower than the
// executors' streaming scan; bench_sql caught the planner choosing the index
// at 20% of the rows where the full scan was 1.7x faster.)
//
// Decisions:
//   - access path per table: full scan, or an index whose leading columns
//     have equality conditions (col = constant), optionally followed by one
//     range condition (<, <=, >, >=, BETWEEN) on the next column;
//   - join: which table is outer, nested loop (inner read once) or index
//     nested loop (inner looked up by an index on the join column);
//   - ORDER BY: skipped when an index already delivers that order;
//   - LIMIT directly above a scan becomes a row budget for the scan.
// Selectivity estimates: col = c -> 1 / distinct; ranges on integers ->
// fraction of [min, max]; other conditions -> 1/3; AND multiplies.

#include <memory>
#include <string>
#include <vector>

#include "minidb/catalog.h"
#include "minidb/sql/ast.h"
#include "minidb/sql/binder.h"
#include "minidb/sql/executor.h"
#include "minidb/sql/stats.h"

namespace minidb {
namespace sql {

struct Plan {
    ExecutorPtr root;
    std::vector<std::string> columns;   // output column names
};

class Planner {
public:
    Planner(ExecContext* ctx, Catalog* catalog, StatsManager* stats) : ctx_(ctx), catalog_(catalog), stats_(stats) {}

    // Binds and plans a SELECT. Throws QueryError (unknown table / column, types, ...).
    Plan PlanSelect(const SelectStmt& s);

    // The cheapest way to find the rows of `table` satisfying `where` (on the
    // table's own row; may be null), for DELETE and UPDATE. The returned
    // executor's CurrentRid() gives each row's RID.
    ExecutorPtr PlanTableAccess(TableInfo* table, const BoundExpr* where);

    static constexpr double kSeqPageCost = 1.0;
    static constexpr double kCpuRowCost = 0.01;
    static constexpr double kIndexDescentCost = 3.0;
    static constexpr double kIndexRowCost = 0.17;

private:
    struct Access;      // a candidate access path (planner.cpp)
    struct OrderWish;   // ORDER BY as positions in one table's row

    // Every sensible access path for one table given its conditions (bound
    // on its own row): the full scan and one per usable index.
    std::vector<Access> Candidates(TableInfo* table, const std::vector<const BoundExpr*>& conds,
                                   const OrderWish* order);
    // The cheapest of them when no order is wanted.
    Access Cheapest(TableInfo* table, const std::vector<const BoundExpr*>& conds);
    ExecutorPtr Build(const Access& a, TableInfo* table, const std::string& alias) const;
    double Selectivity(const BoundExpr& cond, const TableStats& stats) const;
    TableInfo* LookupTable(const std::string& name) const;

    ExecContext* ctx_;
    Catalog* catalog_;
    StatsManager* stats_;
};

}  // namespace sql
}  // namespace minidb
