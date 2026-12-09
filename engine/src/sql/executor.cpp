#include "minidb/sql/executor.h"

#include <algorithm>
#include <cstdio>

#include "minidb/sql/deadline.h"

namespace minidb {
namespace sql {

namespace {

using Clock = std::chrono::steady_clock;

double Ms(Clock::time_point start) { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); }

std::string Fixed(double v, int digits) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*f", digits, v);
    return buf;
}

// Combined row in query order (FROM table's columns first).
Row Combine(const Row& outer, const Row& inner, bool outer_is_first) {
    const Row& first = outer_is_first ? outer : inner;
    const Row& second = outer_is_first ? inner : outer;
    Row out;
    out.reserve(first.size() + second.size());
    out.insert(out.end(), first.begin(), first.end());
    out.insert(out.end(), second.begin(), second.end());
    return out;
}

std::string TableLabel(const TableInfo* table, const std::string& alias) {
    return alias.empty() || alias == table->name ? table->name : table->name + " AS " + alias;
}

}  // namespace


// ---------------------------------------------------------------
// Base
// ---------------------------------------------------------------

void Executor::Open() {
    auto start = Clock::now();
    ++loops;
    DoOpen();
    actual_ms += Ms(start);
}


bool Executor::Next(Row* row) {
    CheckDeadline();
    auto start = Clock::now();
    bool got = DoNext(row);
    actual_ms += Ms(start);
    if (got) ++actual_rows;
    return got;
}


std::string Executor::Explain(bool analyze, int depth) const {
    std::string line(static_cast<std::size_t>(depth) * 2, ' ');
    if (depth > 0) line += "-> ";
    line += Describe();
    line += "  (est. rows=" + Fixed(est_rows, 0) + " cost=" + Fixed(est_cost, 1);
    if (analyze) {
        line += "; actual rows=" + std::to_string(actual_rows);
        if (loops > 1) line += " loops=" + std::to_string(loops);
        line += " time=" + Fixed(actual_ms, 3) + " ms";
    }
    line += ")\n";
    for (const auto& c : children_) line += c->Explain(analyze, depth + 1);
    return line;
}


// ---------------------------------------------------------------
// Scans
// ---------------------------------------------------------------

SeqScanExecutor::SeqScanExecutor(ExecContext* ctx, TableInfo* table, std::string alias, BoundExprPtr filter)
    : ctx_(ctx), table_(table), alias_(std::move(alias)), filter_(std::move(filter)) {}

std::string SeqScanExecutor::Describe() const {
    std::string s = "SeqScan " + TableLabel(table_, alias_);
    if (filter_) s += "  filter: " + filter_->text;
    if (budget_ >= 0) s += "  stop after " + std::to_string(budget_);
    return s;
}

void SeqScanExecutor::DoOpen() {
    // The matching rows are fetched here, in one pass that takes the read lock
    // once; with a row budget the pass stops as soon as enough rows matched.
    rows_.clear();
    pos_ = 0;
    ctx_->tables->ScanEach(ctx_->txn, table_, [&](RID rid, const Row& row) {
        CheckDeadline();
        if (!filter_ || IsTrue(*filter_, row)) rows_.emplace_back(rid, row);
        return budget_ < 0 || static_cast<std::int64_t>(rows_.size()) < budget_;
    });
}

bool SeqScanExecutor::DoNext(Row* row) {
    if (pos_ >= rows_.size()) return false;
    current_rid_ = rows_[pos_].first;
    *row = rows_[pos_].second;
    ++pos_;
    return true;
}


IndexScanExecutor::IndexScanExecutor(ExecContext* ctx, IndexInfo* index, std::string alias, std::vector<Value> lo,
                                     std::vector<Value> hi, std::string key_text, BoundExprPtr filter)
    : ctx_(ctx), index_(index), alias_(std::move(alias)), lo_(std::move(lo)), hi_(std::move(hi)),
      key_text_(std::move(key_text)), filter_(std::move(filter)) {}

std::string IndexScanExecutor::Describe() const {
    std::string s = "IndexScan " + index_->name + " on " + TableLabel(index_->table, alias_);
    s += key_text_.empty() ? "  (full index, in order)" : "  key: " + key_text_;
    if (filter_) s += "  filter: " + filter_->text;
    if (budget_ >= 0) s += "  stop after " + std::to_string(budget_);
    return s;
}

void IndexScanExecutor::DoOpen() {
    rows_.clear();
    pos_ = 0;
    ctx_->tables->IndexScanEach(ctx_->txn, index_, lo_, hi_, [&](RID rid, const Row& row) {
        CheckDeadline();
        if (!filter_ || IsTrue(*filter_, row)) rows_.emplace_back(rid, row);
        return budget_ < 0 || static_cast<std::int64_t>(rows_.size()) < budget_;
    });
}

bool IndexScanExecutor::DoNext(Row* row) {
    if (pos_ >= rows_.size()) return false;
    current_rid_ = rows_[pos_].first;
    *row = rows_[pos_].second;
    ++pos_;
    return true;
}


// ---------------------------------------------------------------
// Filter
// ---------------------------------------------------------------

FilterExecutor::FilterExecutor(ExecutorPtr child, BoundExprPtr predicate) : predicate_(std::move(predicate)) {
    children_.push_back(std::move(child));
}

std::string FilterExecutor::Describe() const { return "Filter " + predicate_->text; }

void FilterExecutor::DoOpen() { children_[0]->Open(); }

bool FilterExecutor::DoNext(Row* row) {
    while (children_[0]->Next(row)) {
        if (IsTrue(*predicate_, *row)) return true;
    }
    return false;
}


// ---------------------------------------------------------------
// Joins
// ---------------------------------------------------------------

NestedLoopJoinExecutor::NestedLoopJoinExecutor(ExecutorPtr outer, ExecutorPtr inner, BoundExprPtr condition,
                                               bool outer_is_first)
    : condition_(std::move(condition)), outer_is_first_(outer_is_first) {
    children_.push_back(std::move(outer));
    children_.push_back(std::move(inner));
}

std::string NestedLoopJoinExecutor::Describe() const {
    return "NestedLoopJoin" + (condition_ ? "  on: " + condition_->text : std::string("  (no condition)"));
}

void NestedLoopJoinExecutor::DoOpen() {
    children_[0]->Open();
    children_[1]->Open();
    inner_rows_.clear();
    Row r;
    while (children_[1]->Next(&r)) inner_rows_.push_back(r);   // the inner side, once
    have_outer_ = false;
    inner_pos_ = 0;
}

bool NestedLoopJoinExecutor::DoNext(Row* row) {
    while (true) {
        if (!have_outer_ || inner_pos_ >= inner_rows_.size()) {
            if (!children_[0]->Next(&outer_row_)) return false;
            have_outer_ = true;
            inner_pos_ = 0;
        }
        while (inner_pos_ < inner_rows_.size()) {
            CheckDeadline();   // a big cross product can take long inside ONE Next()
            Row combined = Combine(outer_row_, inner_rows_[inner_pos_++], outer_is_first_);
            if (!condition_ || IsTrue(*condition_, combined)) {
                *row = std::move(combined);
                return true;
            }
        }
    }
}


IndexNestedLoopJoinExecutor::IndexNestedLoopJoinExecutor(ExecContext* ctx, ExecutorPtr outer, IndexInfo* inner_index,
                                                         std::string inner_alias, BoundExprPtr outer_key,
                                                         BoundExprPtr inner_filter, BoundExprPtr condition,
                                                         bool outer_is_first)
    : ctx_(ctx), index_(inner_index), inner_alias_(std::move(inner_alias)), outer_key_(std::move(outer_key)),
      inner_filter_(std::move(inner_filter)), condition_(std::move(condition)), outer_is_first_(outer_is_first) {
    children_.push_back(std::move(outer));
}

std::string IndexNestedLoopJoinExecutor::Describe() const {
    std::string s = "IndexNestedLoopJoin  inner: IndexScan " + index_->name + " on " +
                    TableLabel(index_->table, inner_alias_) + "  key: " +
                    index_->table->schema.At(index_->columns[0]).name + " = " + outer_key_->text;
    if (inner_filter_) s += "  inner filter: " + inner_filter_->text;
    if (condition_) s += "  on: " + condition_->text;
    return s;
}

void IndexNestedLoopJoinExecutor::DoOpen() {
    children_[0]->Open();
    matches_.clear();
    match_pos_ = 0;
    lookups_ = 0;
}

bool IndexNestedLoopJoinExecutor::DoNext(Row* row) {
    while (true) {
        while (match_pos_ < matches_.size()) {
            Row combined = Combine(outer_row_, matches_[match_pos_++], outer_is_first_);
            if (!condition_ || IsTrue(*condition_, combined)) {
                *row = std::move(combined);
                return true;
            }
        }
        if (!children_[0]->Next(&outer_row_)) return false;
        matches_.clear();
        match_pos_ = 0;
        Value key = Evaluate(*outer_key_, outer_row_);
        if (key.is_null) continue;   // NULL = anything is never true
        ++lookups_;
        ctx_->tables->IndexScanEach(ctx_->txn, index_, {key}, {key}, [&](RID, const Row& inner) {
            CheckDeadline();
            if (!inner_filter_ || IsTrue(*inner_filter_, inner)) matches_.push_back(inner);
            return true;
        });
    }
}


// ---------------------------------------------------------------
// Sort, Limit, Count, Projection
// ---------------------------------------------------------------

SortExecutor::SortExecutor(ExecutorPtr child, std::vector<SortKey> keys) : keys_(std::move(keys)) {
    children_.push_back(std::move(child));
}

std::string SortExecutor::Describe() const {
    std::string s = "Sort by ";
    for (std::size_t i = 0; i < keys_.size(); ++i) {
        if (i > 0) s += ", ";
        s += keys_[i].expr->text + (keys_[i].descending ? " DESC" : "");
    }
    return s;
}

void SortExecutor::DoOpen() {
    children_[0]->Open();
    rows_.clear();
    pos_ = 0;
    Row r;
    while (children_[0]->Next(&r)) rows_.push_back(r);
    // Evaluate each key once per row, not once per comparison.
    std::vector<std::pair<std::vector<Value>, std::size_t>> decorated;
    decorated.reserve(rows_.size());
    for (std::size_t i = 0; i < rows_.size(); ++i) {
        CheckDeadline();
        std::vector<Value> k;
        for (const SortKey& key : keys_) k.push_back(Evaluate(*key.expr, rows_[i]));
        decorated.emplace_back(std::move(k), i);
    }
    std::stable_sort(decorated.begin(), decorated.end(), [&](const auto& a, const auto& b) {
        for (std::size_t k = 0; k < keys_.size(); ++k) {
            int c = CompareValues(a.first[k], b.first[k]);   // NULL first
            if (c != 0) return keys_[k].descending ? c > 0 : c < 0;
        }
        return false;
    });
    std::vector<Row> sorted;
    sorted.reserve(rows_.size());
    for (const auto& d : decorated) sorted.push_back(std::move(rows_[d.second]));
    rows_ = std::move(sorted);
}

bool SortExecutor::DoNext(Row* row) {
    if (pos_ >= rows_.size()) return false;
    *row = rows_[pos_++];
    return true;
}


LimitExecutor::LimitExecutor(ExecutorPtr child, std::int64_t limit) : limit_(limit) {
    children_.push_back(std::move(child));
}

std::string LimitExecutor::Describe() const { return "Limit " + std::to_string(limit_); }

void LimitExecutor::DoOpen() {
    produced_ = 0;
    children_[0]->Open();
}

bool LimitExecutor::DoNext(Row* row) {
    if (produced_ >= limit_) return false;   // never asks the child for more
    if (!children_[0]->Next(row)) return false;
    ++produced_;
    return true;
}


CountExecutor::CountExecutor(ExecutorPtr child) { children_.push_back(std::move(child)); }

std::string CountExecutor::Describe() const { return "Count"; }

void CountExecutor::DoOpen() {
    children_[0]->Open();
    done_ = false;
}

bool CountExecutor::DoNext(Row* row) {
    if (done_) return false;
    std::int64_t n = 0;
    Row r;
    while (children_[0]->Next(&r)) ++n;
    *row = {Value::Integer(n)};
    done_ = true;
    return true;
}


ProjectionExecutor::ProjectionExecutor(ExecutorPtr child, std::vector<BoundExprPtr> exprs)
    : exprs_(std::move(exprs)) {
    children_.push_back(std::move(child));
}

std::string ProjectionExecutor::Describe() const {
    std::string s = "Project ";
    for (std::size_t i = 0; i < exprs_.size(); ++i) s += (i > 0 ? ", " : "") + exprs_[i]->text;
    return s;
}

void ProjectionExecutor::DoOpen() { children_[0]->Open(); }

bool ProjectionExecutor::DoNext(Row* row) {
    Row in;
    if (!children_[0]->Next(&in)) return false;
    row->clear();
    for (const auto& e : exprs_) row->push_back(Evaluate(*e, in));
    return true;
}

}  // namespace sql
}  // namespace minidb
