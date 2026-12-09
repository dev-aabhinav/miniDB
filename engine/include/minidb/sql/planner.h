#pragma once

// Query planner (M6): chooses how to run a SELECT (and how DELETE / UPDATE
// find their rows), using table statistics and a small cost model.
//
// Cost units: reading one heap page sequentially = 1.0.
//   full scan        = pages + rows * 0.01            (CPU per row)
//   index range scan = 3 + matching rows * 0.08       (descend the tree, then one
//                                                       random heap fetch per row)
// 0.08 is calibrated on the M5 table benchmark, where the index scan and the
// full scan of 100,000 rows (1,499 pages) took the same time at ~30% of the
// rows: 0.3 * 100,000 * 0.08 = 2,400 ~ 1,499 + 100,000 * 0.01. So, as
// measured, an index wins for narrow ranges and loses for wide ones.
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
    static constexpr double kIndexRowCost = 0.08;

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
