#pragma once

// Query executors (M6): the Volcano / iterator model.
//
// A plan is a tree of executors. Each has Open() (start, or start again) and
// Next(row) (produce one row, or return false when done). A parent pulls
// rows from its children one at a time:
//
//   Limit(10)                 Next() -> asks Sort for a row
//     Sort(by age)            Open() pulls ALL rows from Filter, sorts them
//       Filter(age > 30)      Next() -> pulls from SeqScan until one passes
//         SeqScan(users)      Next() -> the next row of the table
//
// Scans fetch their matching rows from the storage layer in Open(), in one
// pass under one read lock; when a LIMIT sits directly above them the
// planner gives them a row budget and the pass stops as soon as enough rows
// matched. Sort, the inner side of a nested loop join and Count must see all
// their input before producing anything ("blocking" operators).
//
// Every executor is also a plan node: it carries the planner's estimates and,
// after running, the actual row count and time, so EXPLAIN and EXPLAIN
// ANALYZE print the same tree.

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "minidb/catalog.h"
#include "minidb/rid.h"
#include "minidb/schema.h"
#include "minidb/sql/expression.h"
#include "minidb/table_manager.h"
#include "minidb/transaction.h"

namespace minidb {
namespace sql {

// What executors need at run time; one per statement.
struct ExecContext {
    Transaction* txn = nullptr;
    TableManager* tables = nullptr;
    // How table names in the query map to tables (M7: a visitor's own tables
    // first, then the shared ones). Unset: the catalog's names as they are.
    // Throws QueryError for a name the session may not read.
    std::function<TableInfo*(const std::string&)> resolve_table;
};

class Executor {
public:
    virtual ~Executor() = default;

    // Starts (or restarts) producing rows.
    void Open();
    // The next row; false when there are no more.
    bool Next(Row* row);

    // The RID of the row last returned (scans; passed through by filters).
    // Only meaningful for single-table plans (DELETE / UPDATE use it).
    virtual RID CurrentRid() const { return children_.empty() ? RID{} : children_[0]->CurrentRid(); }

    // One line for EXPLAIN, without estimates: "SeqScan users  filter: age > 30".
    virtual std::string Describe() const = 0;

    // The plan as indented text. With `analyze`, actual rows and time too.
    std::string Explain(bool analyze, int depth = 0) const;

    const std::vector<std::unique_ptr<Executor>>& Children() const { return children_; }

    // Planner estimates.
    double est_rows = 0;
    double est_cost = 0;

    // Measured while running (EXPLAIN ANALYZE).
    std::int64_t actual_rows = 0;
    std::int64_t loops = 0;        // times Open() was called
    double actual_ms = 0;          // time inside this node, children included

protected:
    virtual void DoOpen() = 0;
    virtual bool DoNext(Row* row) = 0;

    std::vector<std::unique_ptr<Executor>> children_;
};

using ExecutorPtr = std::unique_ptr<Executor>;


// Full table scan: every row of the table, in heap order, that passes
// `filter` (on the table's own row; may be null). With a row budget (LIMIT
// directly above) it stops fetching once enough rows passed.
class SeqScanExecutor : public Executor {
public:
    SeqScanExecutor(ExecContext* ctx, TableInfo* table, std::string alias, BoundExprPtr filter);
    std::string Describe() const override;
    RID CurrentRid() const override { return current_rid_; }
    void SetRowBudget(std::int64_t n) { budget_ = n; }

private:
    void DoOpen() override;
    bool DoNext(Row* row) override;

    ExecContext* ctx_;
    TableInfo* table_;
    std::string alias_;
    BoundExprPtr filter_;
    std::int64_t budget_ = -1;
    std::vector<std::pair<RID, Row>> rows_;
    std::size_t pos_ = 0;
    RID current_rid_;
};


// Index range scan: rows whose index-key prefix is in [lo, hi], in index
// order, that pass `filter`. `key_text` describes the range for EXPLAIN.
class IndexScanExecutor : public Executor {
public:
    IndexScanExecutor(ExecContext* ctx, IndexInfo* index, std::string alias, std::vector<Value> lo,
                      std::vector<Value> hi, std::string key_text, BoundExprPtr filter);
    std::string Describe() const override;
    RID CurrentRid() const override { return current_rid_; }
    void SetRowBudget(std::int64_t n) { budget_ = n; }
    IndexInfo* Index() const { return index_; }

private:
    void DoOpen() override;
    bool DoNext(Row* row) override;

    ExecContext* ctx_;
    IndexInfo* index_;
    std::string alias_;
    std::vector<Value> lo_;
    std::vector<Value> hi_;
    std::string key_text_;
    BoundExprPtr filter_;
    std::int64_t budget_ = -1;
    std::vector<std::pair<RID, Row>> rows_;
    std::size_t pos_ = 0;
    RID current_rid_;
};


// Rows of the child that satisfy `predicate`.
class FilterExecutor : public Executor {
public:
    FilterExecutor(ExecutorPtr child, BoundExprPtr predicate);
    std::string Describe() const override;

private:
    void DoOpen() override;
    bool DoNext(Row* row) override;
    BoundExprPtr predicate_;
};


// Nested loop join. The inner side is read ONCE into memory (it is the
// same for every outer row), then each outer row is paired with each inner
// row and `condition` (on the combined row; may be null) is checked.
// Combined rows are always laid out in query order (FROM table first), even
// when the planner made the JOIN table the outer one (`outer_is_first` = false).
class NestedLoopJoinExecutor : public Executor {
public:
    NestedLoopJoinExecutor(ExecutorPtr outer, ExecutorPtr inner, BoundExprPtr condition, bool outer_is_first);
    std::string Describe() const override;

private:
    void DoOpen() override;
    bool DoNext(Row* row) override;

    BoundExprPtr condition_;
    bool outer_is_first_;
    std::vector<Row> inner_rows_;
    Row outer_row_;
    bool have_outer_ = false;
    std::size_t inner_pos_ = 0;
};


// Index nested loop join: for each outer row, look up the matching inner
// rows through an index whose FIRST column equals `outer_key` (an expression
// on the outer row), apply `inner_filter` (on the inner table's row) and
// `condition` (on the combined row).
class IndexNestedLoopJoinExecutor : public Executor {
public:
    IndexNestedLoopJoinExecutor(ExecContext* ctx, ExecutorPtr outer, IndexInfo* inner_index, std::string inner_alias,
                                BoundExprPtr outer_key, BoundExprPtr inner_filter, BoundExprPtr condition,
                                bool outer_is_first);
    std::string Describe() const override;
    std::int64_t InnerLookups() const { return lookups_; }

private:
    void DoOpen() override;
    bool DoNext(Row* row) override;

    ExecContext* ctx_;
    IndexInfo* index_;
    std::string inner_alias_;
    BoundExprPtr outer_key_;
    BoundExprPtr inner_filter_;
    BoundExprPtr condition_;
    bool outer_is_first_;
    Row outer_row_;
    std::vector<Row> matches_;
    std::size_t match_pos_ = 0;
    std::int64_t lookups_ = 0;
};


struct SortKey {
    BoundExprPtr expr;
    bool descending = false;
};

// Reads all child rows, sorts them (stable; NULL first ascending, last
// descending), then returns them in order.
class SortExecutor : public Executor {
public:
    SortExecutor(ExecutorPtr child, std::vector<SortKey> keys);
    std::string Describe() const override;

private:
    void DoOpen() override;
    bool DoNext(Row* row) override;

    std::vector<SortKey> keys_;
    std::vector<Row> rows_;
    std::size_t pos_ = 0;
};


// At most `limit` rows of the child.
class LimitExecutor : public Executor {
public:
    LimitExecutor(ExecutorPtr child, std::int64_t limit);
    std::string Describe() const override;

private:
    void DoOpen() override;
    bool DoNext(Row* row) override;

    std::int64_t limit_;
    std::int64_t produced_ = 0;
};


// One row: the number of child rows.
class CountExecutor : public Executor {
public:
    explicit CountExecutor(ExecutorPtr child);
    std::string Describe() const override;

private:
    void DoOpen() override;
    bool DoNext(Row* row) override;
    bool done_ = false;
};


// Computes the SELECT list from each child row.
class ProjectionExecutor : public Executor {
public:
    ProjectionExecutor(ExecutorPtr child, std::vector<BoundExprPtr> exprs);
    std::string Describe() const override;

private:
    void DoOpen() override;
    bool DoNext(Row* row) override;
    std::vector<BoundExprPtr> exprs_;
};

}  // namespace sql
}  // namespace minidb
