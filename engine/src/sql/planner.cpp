#include "minidb/sql/planner.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>

namespace minidb {
namespace sql {

// ---------------------------------------------------------------
// Conditions on one column
// ---------------------------------------------------------------

namespace {

enum class PredKind { kEq, kLt, kLe, kGt, kGe, kBetween, kIsNull, kNotNull, kNever, kOther };

// A condition of the form <column> <op> <constant>, as the planner sees it.
struct ColPred {
    PredKind kind = PredKind::kOther;
    int column = -1;
    Value a;   // the constant (BETWEEN: the low end)
    Value b;   // BETWEEN: the high end
};

PredKind Flip(PredKind k) {   // 5 < col  is  col > 5
    switch (k) {
        case PredKind::kLt: return PredKind::kGt;
        case PredKind::kLe: return PredKind::kGe;
        case PredKind::kGt: return PredKind::kLt;
        case PredKind::kGe: return PredKind::kLe;
        default: return k;
    }
}

ColPred Analyze(const BoundExpr& c) {
    ColPred p;
    if (c.kind == ExprKind::kCompare) {
        const BoundExpr* col = c.children[0].get();
        const BoundExpr* lit = c.children[1].get();
        bool flipped = false;
        if (col->kind != ExprKind::kColumn) {
            std::swap(col, lit);
            flipped = true;
        }
        if (col->kind != ExprKind::kColumn || lit->kind != ExprKind::kLiteral) return p;
        p.column = col->column;
        if (lit->literal.is_null) {
            p.kind = PredKind::kNever;   // anything = NULL is never true
            return p;
        }
        p.a = lit->literal;
        static const std::pair<const char*, PredKind> kOps[] = {
            {"=", PredKind::kEq}, {"<", PredKind::kLt}, {"<=", PredKind::kLe}, {">", PredKind::kGt}, {">=", PredKind::kGe}};
        for (const auto& [op, kind] : kOps) {
            if (c.op == op) p.kind = flipped ? Flip(kind) : kind;
        }
        return p;   // "!=" stays kOther
    }
    if (c.kind == ExprKind::kBetween && c.children[0]->kind == ExprKind::kColumn &&
        c.children[1]->kind == ExprKind::kLiteral && c.children[2]->kind == ExprKind::kLiteral) {
        p.column = c.children[0]->column;
        p.a = c.children[1]->literal;
        p.b = c.children[2]->literal;
        p.kind = (p.a.is_null || p.b.is_null) ? PredKind::kNever : PredKind::kBetween;
        return p;
    }
    if (c.kind == ExprKind::kIsNull && c.children[0]->kind == ExprKind::kColumn) {
        p.column = c.children[0]->column;
        p.kind = c.negated ? PredKind::kNotNull : PredKind::kIsNull;
    }
    return p;
}

// Integer fraction of [min, max] covered by [lo, hi] (inclusive).
double RangeFraction(const ColumnStats& cs, std::int64_t lo, std::int64_t hi) {
    if (cs.min.is_null || cs.max.is_null || cs.min.type != TypeId::kInteger) return 1.0 / 3;
    long double mn = cs.min.integer, mx = cs.max.integer;
    long double l = std::max<long double>(lo, mn), h = std::min<long double>(hi, mx);
    if (h < l) return 0;
    return static_cast<double>((h - l + 1) / (mx - mn + 1));
}

constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();

}  // namespace


struct Planner::OrderWish {
    std::vector<int> columns;   // positions in the table's row, ORDER BY order
    bool ascending = true;      // all keys ascending (an index only gives ascending order)
};

struct Planner::Access {
    IndexInfo* index = nullptr;              // nullptr: full table scan
    std::vector<Value> lo, hi;               // index range (prefix values)
    std::string key_text;                    // the range, for EXPLAIN
    std::vector<const BoundExpr*> filter;    // checked on every fetched row
    double rows = 0;                         // rows it returns (after filter)
    double fetched = 0;                      // rows it fetches
    double cost = 0;
    bool ordered = false;                    // delivers the wanted ORDER BY
};


double Planner::Selectivity(const BoundExpr& c, const TableStats& st) const {
    if (c.kind == ExprKind::kAnd) return Selectivity(*c.children[0], st) * Selectivity(*c.children[1], st);
    if (c.kind == ExprKind::kOr) {
        double a = Selectivity(*c.children[0], st), b = Selectivity(*c.children[1], st);
        return a + b - a * b;
    }
    if (c.kind == ExprKind::kNot) return 1.0 - Selectivity(*c.children[0], st);
    ColPred p = Analyze(c);
    if (p.column < 0 || p.column >= static_cast<int>(st.columns.size())) {
        return p.kind == PredKind::kNever ? 0.0 : 1.0 / 3;
    }
    const ColumnStats& cs = st.columns[static_cast<std::size_t>(p.column)];
    double n = std::max<double>(1, static_cast<double>(st.rows));
    double non_null = 1.0 - static_cast<double>(cs.nulls) / n;
    bool integer = !p.a.is_null && p.a.type == TypeId::kInteger;
    switch (p.kind) {
        case PredKind::kNever: return 0;
        case PredKind::kEq:
            if (cs.distinct == 0) return 0;
            if (integer && !cs.min.is_null && (p.a.integer < cs.min.integer || p.a.integer > cs.max.integer)) return 0;
            return non_null / static_cast<double>(cs.distinct);
        case PredKind::kLt: return integer ? non_null * RangeFraction(cs, kMin, p.a.integer == kMin ? kMin : p.a.integer - 1) : 1.0 / 3;
        case PredKind::kLe: return integer ? non_null * RangeFraction(cs, kMin, p.a.integer) : 1.0 / 3;
        case PredKind::kGt: return integer ? non_null * RangeFraction(cs, p.a.integer == kMax ? kMax : p.a.integer + 1, kMax) : 1.0 / 3;
        case PredKind::kGe: return integer ? non_null * RangeFraction(cs, p.a.integer, kMax) : 1.0 / 3;
        case PredKind::kBetween: return integer ? non_null * RangeFraction(cs, p.a.integer, p.b.integer) : 1.0 / 9;
        case PredKind::kIsNull: return static_cast<double>(cs.nulls) / n;
        case PredKind::kNotNull: return non_null;
        case PredKind::kOther: return 1.0 / 3;
    }
    return 1.0 / 3;
}


TableInfo* Planner::LookupTable(const std::string& name) const {
    if (ctx_->resolve_table) return ctx_->resolve_table(name);
    TableInfo* t = catalog_->GetTable(name);
    if (t == nullptr) throw QueryError("no table '" + name + "'");
    return t;
}


std::vector<Planner::Access> Planner::Candidates(TableInfo* table, const std::vector<const BoundExpr*>& conds,
                                                 const OrderWish* order) {
    TableStats st = stats_->Get(table);
    double n = static_cast<double>(st.rows);
    double sel_all = 1.0;
    for (const BoundExpr* c : conds) sel_all *= Selectivity(*c, st);
    double out_rows = n * sel_all;

    std::vector<Access> out;
    Access seq;
    seq.filter = conds;
    seq.rows = out_rows;
    seq.fetched = n;
    seq.cost = static_cast<double>(st.pages) * kSeqPageCost + n * kCpuRowCost;
    out.push_back(seq);

    for (IndexInfo* index : catalog_->IndexesOf(table)) {
        const Schema& schema = table->schema;
        Access a;
        a.index = index;
        std::set<const BoundExpr*> exact;   // conditions the range satisfies exactly
        double sel_index = 1.0;
        std::size_t k = 0;

        // 1) Equality on leading columns: col0 = c0 AND col1 = c1 ...
        for (; k < index->columns.size(); ++k) {
            int col = static_cast<int>(index->columns[k]);
            const BoundExpr* found = nullptr;
            ColPred fp;
            for (const BoundExpr* c : conds) {
                ColPred p = Analyze(*c);
                if (p.kind == PredKind::kEq && p.column == col && p.a.type == schema.At(index->columns[k]).type) {
                    found = c;
                    fp = p;
                    break;
                }
            }
            if (found == nullptr) break;
            a.lo.push_back(fp.a);
            a.hi.push_back(fp.a);
            exact.insert(found);
            sel_index *= Selectivity(*found, st);
            a.key_text += (a.key_text.empty() ? "" : " AND ") + found->text;
        }
        const std::size_t eq_count = k;   // leading columns fixed by equalities

        // 2) One range on the next column: the tightest low and high bound.
        bool have_lo = false, have_hi = false;
        if (k < index->columns.size()) {
            int col = static_cast<int>(index->columns[k]);
            TypeId type = schema.At(index->columns[k]).type;
            Value lo, hi;
            std::vector<const BoundExpr*> range_conds;
            for (const BoundExpr* c : conds) {
                ColPred p = Analyze(*c);
                if (p.column != col || p.a.is_null || p.a.type != type) continue;
                bool integer = type == TypeId::kInteger;
                auto raise_lo = [&](Value v, bool strict) {
                    if (strict && integer) {
                        if (v.integer == kMax) return false;   // col > MAX: nothing; leave it to the filter
                        v.integer += 1;
                    }
                    if (!have_lo || CompareValues(v, lo) > 0) lo = v;
                    have_lo = true;
                    return !strict || integer;   // a strict string bound stays in the filter
                };
                auto lower_hi = [&](Value v, bool strict) {
                    if (strict && integer) {
                        if (v.integer == kMin) return false;
                        v.integer -= 1;
                    }
                    if (!have_hi || CompareValues(v, hi) < 0) hi = v;
                    have_hi = true;
                    return !strict || integer;
                };
                bool used = false, is_exact = false;
                switch (p.kind) {
                    case PredKind::kGe: used = true; is_exact = raise_lo(p.a, false); break;
                    case PredKind::kGt: used = true; is_exact = raise_lo(p.a, true); break;
                    case PredKind::kLe: used = true; is_exact = lower_hi(p.a, false); break;
                    case PredKind::kLt: used = true; is_exact = lower_hi(p.a, true); break;
                    case PredKind::kBetween:
                        if (p.b.type != type) break;
                        used = true;
                        is_exact = raise_lo(p.a, false) && lower_hi(p.b, false);
                        break;
                    default: break;
                }
                if (used) {
                    range_conds.push_back(c);
                    if (is_exact) exact.insert(c);
                }
            }
            if (!have_lo && have_hi) {
                // Only an upper bound: start at the smallest NON-NULL value.
                // NULLs sort first in the index and `col < x` is never true
                // for them, but a range starting at the very beginning would
                // include them (and the condition is not re-checked).
                lo = type == TypeId::kInteger ? Value::Integer(kMin) : Value::Varchar("");
                have_lo = true;
            }
            if (have_lo) a.lo.push_back(lo);
            if (have_hi) a.hi.push_back(hi);
            for (const BoundExpr* c : range_conds) {
                sel_index *= Selectivity(*c, st);
                a.key_text += (a.key_text.empty() ? "" : " AND ") + c->text;
            }
        }

        // 3) Does it deliver ORDER BY? Index order is (col0, col1, ...); with
        //    the first j columns fixed by equalities, rows come ordered by
        //    col_j, col_j+1, ... So ORDER BY must be ascending and equal to
        //    index columns j .. j+m-1 for some j <= number of equalities.
        if (order != nullptr && order->ascending && !order->columns.empty()) {
            for (std::size_t j = 0; j <= eq_count && !a.ordered; ++j) {
                if (j + order->columns.size() > index->columns.size()) break;
                bool match = true;
                for (std::size_t m = 0; m < order->columns.size(); ++m) {
                    match = match && static_cast<int>(index->columns[j + m]) == order->columns[m];
                }
                a.ordered = match;
            }
        }

        bool narrows = !a.lo.empty() || !a.hi.empty();
        if (!narrows && !a.ordered) continue;   // a full index scan helps only for ORDER BY

        for (const BoundExpr* c : conds) {
            if (!exact.count(c)) a.filter.push_back(c);
        }
        a.fetched = n * sel_index;
        a.rows = out_rows;
        a.cost = kIndexDescentCost + a.fetched * (kIndexRowCost + kCpuRowCost);
        out.push_back(a);
    }
    return out;
}


Planner::Access Planner::Cheapest(TableInfo* table, const std::vector<const BoundExpr*>& conds) {
    std::vector<Access> c = Candidates(table, conds, nullptr);
    return *std::min_element(c.begin(), c.end(), [](const Access& x, const Access& y) { return x.cost < y.cost; });
}


ExecutorPtr Planner::Build(const Access& a, TableInfo* table, const std::string& alias) const {
    std::vector<BoundExprPtr> parts;
    for (const BoundExpr* c : a.filter) parts.push_back(c->Clone());
    BoundExprPtr filter = AndAll(std::move(parts));
    ExecutorPtr e;
    if (a.index == nullptr) {
        e = std::make_unique<SeqScanExecutor>(ctx_, table, alias, std::move(filter));
    } else {
        e = std::make_unique<IndexScanExecutor>(ctx_, a.index, alias, a.lo, a.hi, a.key_text, std::move(filter));
    }
    e->est_rows = a.rows;
    e->est_cost = a.cost;
    return e;
}


ExecutorPtr Planner::PlanTableAccess(TableInfo* table, const BoundExpr* where) {
    std::vector<const BoundExpr*> conds;
    if (where != nullptr) conds = Conjuncts(*where);
    return Build(Cheapest(table, conds), table, table->name);
}


// ---------------------------------------------------------------
// SELECT
// ---------------------------------------------------------------

namespace {

double SortCost(double rows) { return rows <= 1 ? 0 : rows * std::log2(rows) * Planner::kCpuRowCost; }

// Which scope tables (by index) does `e` read?
std::set<int> TablesUsed(const BoundExpr& e, const Scope& scope) {
    std::vector<int> cols;
    ColumnsUsed(e, &cols);
    std::set<int> out;
    for (int c : cols) {
        for (std::size_t t = 0; t < scope.size(); ++t) {
            int end = scope[t].offset + static_cast<int>(scope[t].table->schema.NumColumns());
            if (c >= scope[t].offset && c < end) out.insert(static_cast<int>(t));
        }
    }
    return out;
}

}  // namespace


Plan Planner::PlanSelect(const SelectStmt& s) {
    // 1) Scope: the FROM table, then the JOIN table.
    Scope scope;
    scope.push_back({s.from.Name(), LookupTable(s.from.table), 0});
    if (s.join) {
        if (s.join->Name() == s.from.Name()) {
            throw QueryError("table name '" + s.join->Name() + "' is used twice: give one an alias");
        }
        scope.push_back({s.join->Name(), LookupTable(s.join->table),
                         static_cast<int>(scope[0].table->schema.NumColumns())});
    }

    // 2) Bind everything.
    std::vector<BoundExprPtr> owned;   // keeps the bound conditions alive
    std::vector<const BoundExpr*> conds;
    for (const Expr* clause : {s.join_on.get(), s.where.get()}) {
        if (clause == nullptr) continue;
        owned.push_back(BindCondition(*clause, scope, clause == s.where.get() ? "WHERE" : "ON"));
        for (const BoundExpr* c : Conjuncts(*owned.back())) conds.push_back(c);
    }
    std::vector<SortKey> sort_keys;
    for (const OrderItem& o : s.order_by) {
        BoundExprPtr e = Bind(*o.expr, scope);
        if (e->is_bool) throw QueryError("ORDER BY needs a value, found the condition " + e->text);
        sort_keys.push_back({std::move(e), o.descending});
    }

    Plan plan;
    ExecutorPtr root;
    bool scan_is_top = false;   // can LIMIT become a row budget of the scan?

    if (!s.join) {
        // 3a) One table: pick the cheapest access path, counting the sort it
        //     would need and how much of it a LIMIT lets us skip.
        TableInfo* t = scope[0].table;
        OrderWish wish;
        bool wish_ok = !sort_keys.empty();
        for (const SortKey& k : sort_keys) {
            wish_ok = wish_ok && k.expr->kind == ExprKind::kColumn;
            if (wish_ok) wish.columns.push_back(k.expr->column);
            wish.ascending = wish.ascending && !k.descending;
        }
        std::vector<Access> cands = Candidates(t, conds, wish_ok ? &wish : nullptr);
        double best_total = std::numeric_limits<double>::infinity();
        const Access* best = nullptr;
        for (const Access& a : cands) {
            bool needs_sort = !sort_keys.empty() && !a.ordered;
            double total = a.cost;
            if (needs_sort) {
                total += SortCost(a.rows);
            } else if (s.limit && !s.count_star && a.rows > 0) {
                // A pipeline that can stop early pays only for what it reads.
                total *= std::min(1.0, static_cast<double>(*s.limit) / a.rows);
            }
            if (total < best_total) {
                best_total = total;
                best = &a;
            }
        }
        root = Build(*best, t, scope[0].name);
        if (!sort_keys.empty() && !best->ordered) {
            double rows = root->est_rows;
            double cost = root->est_cost + SortCost(rows);
            root = std::make_unique<SortExecutor>(std::move(root), std::move(sort_keys));
            root->est_rows = rows;
            root->est_cost = cost;
        } else {
            scan_is_top = true;
        }
    } else {
        // 3b) Two tables. Conditions on one table go to its scan; the rest is
        //     checked on the combined row.
        std::vector<const BoundExpr*> only[2];
        std::vector<const BoundExpr*> both;
        for (const BoundExpr* c : conds) {
            std::set<int> used = TablesUsed(*c, scope);
            if (used.size() == 1) {
                only[*used.begin()].push_back(c);
            } else {
                both.push_back(c);
            }
        }
        // Rebased copies: each single-table condition on its table's own row.
        std::vector<BoundExprPtr> rebased_owned;
        std::vector<const BoundExpr*> only_rebased[2];
        for (int t = 0; t < 2; ++t) {
            for (const BoundExpr* c : only[t]) {
                rebased_owned.push_back(Rebase(*c, scope[static_cast<std::size_t>(t)].offset));
                only_rebased[t].push_back(rebased_owned.back().get());
            }
        }
        TableStats stats[2] = {stats_->Get(scope[0].table), stats_->Get(scope[1].table)};

        // Estimated join size: equalities between the tables -> 1 / max(distinct).
        double join_sel = 1.0;
        for (const BoundExpr* c : both) {
            if (c->kind == ExprKind::kCompare && c->op == "=" && c->children[0]->kind == ExprKind::kColumn &&
                c->children[1]->kind == ExprKind::kColumn) {
                double d = 1;
                for (const auto& side : c->children) {
                    for (int t = 0; t < 2; ++t) {
                        int local = side->column - scope[static_cast<std::size_t>(t)].offset;
                        if (local >= 0 && local < static_cast<int>(stats[t].columns.size())) {
                            d = std::max<double>(d, static_cast<double>(stats[t].columns[static_cast<std::size_t>(local)].distinct));
                        }
                    }
                }
                join_sel /= d;
            } else {
                join_sel /= 3;
            }
        }

        struct JoinChoice {
            double cost = std::numeric_limits<double>::infinity();
            int outer = 0;
            bool index_join = false;
            IndexInfo* index = nullptr;
            const BoundExpr* outer_key = nullptr;   // on the combined row
        } best;
        Access outer_access[2] = {Cheapest(scope[0].table, only_rebased[0]), Cheapest(scope[1].table, only_rebased[1])};
        for (int outer = 0; outer < 2; ++outer) {
            int inner = 1 - outer;
            const Access& oa = outer_access[outer];
            const Access& ia = outer_access[inner];
            double nl = oa.cost + ia.cost + oa.rows * ia.rows * kCpuRowCost;
            if (nl < best.cost) best = {nl, outer, false, nullptr, nullptr};
            // Index nested loop: an equality outer.col = inner.col with an
            // index whose first column is inner.col.
            for (const BoundExpr* c : both) {
                if (c->kind != ExprKind::kCompare || c->op != "=") continue;
                for (int side = 0; side < 2; ++side) {
                    const BoundExpr* in_col = c->children[static_cast<std::size_t>(side)].get();
                    const BoundExpr* out_e = c->children[static_cast<std::size_t>(1 - side)].get();
                    if (in_col->kind != ExprKind::kColumn) continue;
                    if (TablesUsed(*in_col, scope) != std::set<int>{inner}) continue;
                    if (TablesUsed(*out_e, scope) != std::set<int>{outer}) continue;
                    int local = in_col->column - scope[static_cast<std::size_t>(inner)].offset;
                    for (IndexInfo* idx : catalog_->IndexesOf(scope[static_cast<std::size_t>(inner)].table)) {
                        if (static_cast<int>(idx->columns[0]) != local) continue;
                        double distinct = std::max<double>(
                            1, static_cast<double>(stats[inner].columns[static_cast<std::size_t>(local)].distinct));
                        double per_key = static_cast<double>(stats[inner].rows) / distinct;
                        double cost = oa.cost + oa.rows * (kIndexDescentCost + per_key * (kIndexRowCost + kCpuRowCost));
                        if (cost < best.cost) best = {cost, outer, true, idx, out_e};
                    }
                }
            }
        }

        int outer = best.outer;
        int inner = 1 - outer;
        bool outer_is_first = outer == 0;
        double rows = outer_access[0].rows * outer_access[1].rows * join_sel;
        ExecutorPtr outer_exec = Build(outer_access[outer], scope[static_cast<std::size_t>(outer)].table,
                                       scope[static_cast<std::size_t>(outer)].name);
        std::vector<BoundExprPtr> cond_parts;
        for (const BoundExpr* c : both) cond_parts.push_back(c->Clone());
        if (best.index_join) {
            std::vector<BoundExprPtr> inner_parts;
            for (const BoundExpr* c : only_rebased[inner]) inner_parts.push_back(c->Clone());
            BoundExprPtr outer_key = Rebase(*best.outer_key, scope[static_cast<std::size_t>(outer)].offset);
            root = std::make_unique<IndexNestedLoopJoinExecutor>(
                ctx_, std::move(outer_exec), best.index, scope[static_cast<std::size_t>(inner)].name,
                std::move(outer_key), AndAll(std::move(inner_parts)), AndAll(std::move(cond_parts)), outer_is_first);
        } else {
            ExecutorPtr inner_exec = Build(outer_access[inner], scope[static_cast<std::size_t>(inner)].table,
                                           scope[static_cast<std::size_t>(inner)].name);
            root = std::make_unique<NestedLoopJoinExecutor>(std::move(outer_exec), std::move(inner_exec),
                                                            AndAll(std::move(cond_parts)), outer_is_first);
        }
        root->est_rows = rows;
        root->est_cost = best.cost;
        if (!sort_keys.empty()) {
            double cost = root->est_cost + SortCost(rows);
            root = std::make_unique<SortExecutor>(std::move(root), std::move(sort_keys));
            root->est_rows = rows;
            root->est_cost = cost;
        }
    }

    // 4) COUNT(*) or the SELECT list.
    if (s.count_star) {
        double cost = root->est_cost;
        root = std::make_unique<CountExecutor>(std::move(root));
        root->est_rows = 1;
        root->est_cost = cost;
        plan.columns = {"count"};
        scan_is_top = false;
    } else if (s.star) {
        for (const ScopeTable& t : scope) {
            for (const Column& c : t.table->schema.Columns()) {
                plan.columns.push_back(scope.size() > 1 ? t.name + "." + c.name : c.name);
            }
        }
    } else {
        std::vector<BoundExprPtr> exprs;
        for (const SelectItem& item : s.items) {
            BoundExprPtr e = Bind(*item.expr, scope);
            plan.columns.push_back(e->text);
            exprs.push_back(std::move(e));
        }
        double rows = root->est_rows, cost = root->est_cost;
        // Projection does not block, so a budget below it still works.
        ExecutorPtr scan = std::move(root);
        root = std::make_unique<ProjectionExecutor>(std::move(scan), std::move(exprs));
        root->est_rows = rows;
        root->est_cost = cost;
    }

    // 5) LIMIT. Directly above a scan (through a projection) it becomes the
    //    scan's row budget, so the scan stops early.
    if (s.limit) {
        if (scan_is_top) {
            Executor* scan = root.get();
            while (!scan->Children().empty()) scan = scan->Children()[0].get();
            if (auto* seq = dynamic_cast<SeqScanExecutor*>(scan)) seq->SetRowBudget(*s.limit);
            if (auto* idx = dynamic_cast<IndexScanExecutor*>(scan)) idx->SetRowBudget(*s.limit);
        }
        double rows = std::min(root->est_rows, static_cast<double>(*s.limit));
        double cost = root->est_cost;
        if (scan_is_top && root->est_rows > 0) cost *= std::min(1.0, static_cast<double>(*s.limit) / root->est_rows);
        root = std::make_unique<LimitExecutor>(std::move(root), *s.limit);
        root->est_rows = rows;
        root->est_cost = cost;
    }
    plan.root = std::move(root);
    return plan;
}

}  // namespace sql
}  // namespace minidb
