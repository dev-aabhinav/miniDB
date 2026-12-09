#include "minidb/sql/session.h"

#include <chrono>
#include <stdexcept>

#include "minidb/lock_manager.h"
#include "minidb/sql/binder.h"
#include "minidb/sql/deadline.h"
#include "minidb/sql/lexer.h"
#include "minidb/sql/parser.h"
#include "minidb/sql/planner.h"

namespace minidb {
namespace sql {

namespace {

using Clock = std::chrono::steady_clock;

QueryResult Error(const std::string& message) {
    QueryResult r;
    r.ok = false;
    r.error = message;
    return r;
}

template <typename T>
bool Is(const Statement& s) {
    return std::holds_alternative<T>(s.body);
}

}  // namespace


std::string QueryResult::Format() const {
    if (!ok) return "ERROR: " + error + "\n";
    std::string out;
    if (!plan.empty()) out += plan;
    if (columns.empty()) return out + message + "\n";
    std::vector<std::vector<std::string>> cells;
    std::vector<std::size_t> width;
    for (const std::string& c : columns) width.push_back(c.size());
    for (const Row& row : rows) {
        std::vector<std::string> line;
        for (std::size_t i = 0; i < row.size(); ++i) {
            line.push_back(row[i].ToString());
            if (i < width.size()) width[i] = std::max(width[i], line.back().size());
        }
        cells.push_back(std::move(line));
    }
    auto pad = [](const std::string& s, std::size_t w) { return s + std::string(w - std::min(w, s.size()), ' '); };
    for (std::size_t i = 0; i < columns.size(); ++i) out += (i ? " | " : "") + pad(columns[i], width[i]);
    out += "\n";
    for (std::size_t i = 0; i < columns.size(); ++i) out += (i ? "-+-" : "") + std::string(width[i], '-');
    out += "\n";
    for (const auto& line : cells) {
        for (std::size_t i = 0; i < line.size(); ++i) out += (i ? " | " : "") + pad(line[i], width[i]);
        out += "\n";
    }
    return out + "(" + std::to_string(rows.size()) + (rows.size() == 1 ? " row)\n" : " rows)\n");
}


Session::Session(Database* db, IsolationLevel default_isolation, SessionPolicy policy)
    : db_(db), tables_(db->Catalog(), db->Locks()), default_isolation_(default_isolation),
      policy_(std::move(policy)) {}


namespace {

void ReplaceAll(std::string* s, const std::string& from, const std::string& to) {
    for (std::size_t pos = s->find(from); pos != std::string::npos; pos = s->find(from, pos + to.size())) {
        s->replace(pos, from.size(), to);
    }
}

bool HasVisitorPrefix(const std::string& name) { return name.rfind("v_", 0) == 0; }

}  // namespace


void Session::HidePrefix(QueryResult* r) const {
    if (policy_.table_prefix.empty()) return;
    for (std::string* text : {&r->error, &r->message, &r->plan}) ReplaceAll(text, policy_.table_prefix, "");
    for (std::string& c : r->columns) ReplaceAll(&c, policy_.table_prefix, "");
}


std::string Session::InternalName(const std::string& name) const {
    if (policy_.table_prefix.empty()) return name;
    if (HasVisitorPrefix(name)) throw QueryError("names starting with v_ are reserved");
    return policy_.table_prefix + name;
}


std::size_t Session::OwnTableCount() const {
    std::size_t n = 0;
    for (TableInfo* t : db_->Catalog()->Tables()) n += t->name.rfind(policy_.table_prefix, 0) == 0;
    return n;
}


TableInfo* Session::ResolveTable(const std::string& name, bool for_write) const {
    Catalog* catalog = db_->Catalog();
    const std::string& prefix = policy_.table_prefix;
    if (!prefix.empty()) {
        if (HasVisitorPrefix(name)) throw QueryError("no table '" + name + "'");   // others' internals
        if (TableInfo* own = catalog->GetTable(prefix + name)) return own;
    }
    TableInfo* t = catalog->GetTable(name);
    if (t == nullptr || (!prefix.empty() && HasVisitorPrefix(t->name))) {
        throw QueryError("no table '" + name + "'");
    }
    if (for_write && policy_.shared_tables_read_only) {
        throw QueryError("table '" + name + "' is shared and read-only: CREATE TABLE your own to write");
    }
    return t;
}


Session::~Session() {
    if (txn_ != nullptr) {
        try {
            db_->Abort(txn_);
        } catch (...) {
            // Destructors must not throw; recovery would roll it back anyway.
        }
    }
}


bool Session::RollbackOpenTransaction() {
    if (txn_ == nullptr) return false;
    Transaction* t = txn_;
    txn_ = nullptr;
    db_->Abort(t);
    return true;
}


QueryResult Session::Execute(std::string_view sql) {
    auto start = Clock::now();
    QueryResult r;
    try {
        Statement stmt = Parse(sql);
        StatementDeadline deadline(policy_.statement_timeout);
        r = Run(stmt);
    } catch (const SqlError& e) {
        r = Error(e.what());
        r.error_line = e.Line();
        r.error_column = e.Column();
    }
    HidePrefix(&r);
    r.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    return r;
}


std::vector<QueryResult> Session::ExecuteScript(std::string_view sql) {
    std::vector<QueryResult> out;
    std::vector<Statement> stmts;
    try {
        stmts = ParseScript(sql);
    } catch (const SqlError& e) {
        QueryResult r = Error(e.what());
        r.error_line = e.Line();
        r.error_column = e.Column();
        out.push_back(r);
        return out;
    }
    for (const Statement& s : stmts) {
        auto start = Clock::now();
        QueryResult r;
        {
            StatementDeadline deadline(policy_.statement_timeout);
            r = Run(s);
        }
        HidePrefix(&r);
        r.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        out.push_back(r);
        if (!r.ok) break;
    }
    return out;
}


QueryResult Session::Run(const Statement& stmt) {
    // ---- transaction control ----
    if (Is<BeginStmt>(stmt)) {
        if (txn_ != nullptr) return Error("a transaction is already in progress");
        const auto& b = std::get<BeginStmt>(stmt.body);
        txn_ = db_->Begin(b.isolation.value_or(default_isolation_));
        QueryResult r;
        r.message = "BEGIN";
        return r;
    }
    if (Is<CommitStmt>(stmt) || Is<RollbackStmt>(stmt)) {
        if (txn_ == nullptr) return Error("no transaction in progress");
        Transaction* t = txn_;
        txn_ = nullptr;
        QueryResult r;
        if (Is<CommitStmt>(stmt)) {
            db_->Commit(t);
            r.message = "COMMIT";
        } else {
            db_->Abort(t);
            r.message = "ROLLBACK";
        }
        return r;
    }

    // ---- DDL and ANALYZE: outside transactions ----
    if (Is<CreateTableStmt>(stmt) || Is<CreateIndexStmt>(stmt) || Is<DropTableStmt>(stmt)) {
        if (txn_ != nullptr) {
            return Error(std::string(Is<DropTableStmt>(stmt) ? "DROP" : "CREATE") +
                         " cannot run inside a transaction (it commits on its own): COMMIT or ROLLBACK first");
        }
        try {
            QueryResult r;
            if (Is<CreateTableStmt>(stmt)) {
                const auto& c = std::get<CreateTableStmt>(stmt.body);
                if (policy_.max_tables > 0 && OwnTableCount() >= policy_.max_tables) {
                    return Error("you can have at most " + std::to_string(policy_.max_tables) +
                                 " tables: DROP TABLE one first");
                }
                db_->Catalog()->CreateTable(InternalName(c.table), Schema(c.columns));
                r.message = "CREATE TABLE";
            } else if (Is<CreateIndexStmt>(stmt)) {
                const auto& c = std::get<CreateIndexStmt>(stmt.body);
                TableInfo* t = ResolveTable(c.table, true);
                db_->Catalog()->CreateIndex(InternalName(c.index), t->name, c.columns, c.unique);
                r.message = "CREATE INDEX";
            } else {
                TableInfo* t = ResolveTable(std::get<DropTableStmt>(stmt.body).table, true);
                db_->Catalog()->DropTable(t->name);
                r.message = "DROP TABLE";
            }
            return r;
        } catch (const QueryError& e) {
            return Error(e.what());
        } catch (const DuplicateKeyError& e) {
            return Error(e.what());
        } catch (const std::invalid_argument& e) {
            return Error(e.what());
        } catch (const TransactionAbortedError&) {
            return Error("CREATE INDEX was chosen as a deadlock victim and rolled back; try again");
        }
    }
    if (Is<AnalyzeStmt>(stmt)) {
        const auto& a = std::get<AnalyzeStmt>(stmt.body);
        QueryResult r;
        try {
            if (a.table.empty()) {
                // Every table this session can see (not other visitors').
                for (TableInfo* t : db_->Catalog()->Tables()) {
                    bool visible = policy_.table_prefix.empty() || !HasVisitorPrefix(t->name) ||
                                   t->name.rfind(policy_.table_prefix, 0) == 0;
                    if (visible) db_->Stats()->Analyze(t);
                }
            } else {
                db_->Stats()->Analyze(ResolveTable(a.table, false));
            }
        } catch (const QueryError& e) {
            return Error(e.what());
        }
        r.message = "ANALYZE";
        return r;
    }

    return RunInTransaction(stmt);
}


QueryResult Session::RunInTransaction(const Statement& stmt) {
    bool autocommit = txn_ == nullptr;
    Transaction* txn = autocommit ? db_->Begin(default_isolation_) : txn_;
    std::string failure;
    try {
        QueryResult r;
        if (Is<SelectStmt>(stmt)) {
            r = RunSelect(std::get<SelectStmt>(stmt.body), stmt, txn);
        } else if (Is<InsertStmt>(stmt)) {
            r = RunInsert(std::get<InsertStmt>(stmt.body), stmt, txn);
        } else if (Is<DeleteStmt>(stmt)) {
            r = RunDelete(std::get<DeleteStmt>(stmt.body), stmt, txn);
        } else {
            r = RunUpdate(std::get<UpdateStmt>(stmt.body), stmt, txn);
        }
        if (autocommit) db_->Commit(txn);
        return r;
    } catch (const QueryError& e) {
        failure = e.what();
    } catch (const DuplicateKeyError& e) {
        failure = e.what();
    } catch (const std::invalid_argument& e) {   // a row that does not fit the schema
        failure = e.what();
    } catch (const TransactionAbortedError&) {
        failure = "deadlock: this transaction was chosen as the victim";
    }
    // Any failure rolls back the whole transaction (see the header).
    db_->Abort(txn);
    if (!autocommit) {
        txn_ = nullptr;
        failure += "; the transaction was rolled back";
    }
    return Error(failure);
}


QueryResult Session::RunSelect(const SelectStmt& s, const Statement& stmt, Transaction* txn) {
    ExecContext ctx{txn, &tables_, [this](const std::string& name) { return ResolveTable(name, false); }};
    Planner planner(&ctx, db_->Catalog(), db_->Stats());
    Plan plan = planner.PlanSelect(s);
    QueryResult r;
    if (stmt.explain && !stmt.explain_analyze) {
        r.plan = plan.root->Explain(false);
        r.message = "EXPLAIN";
        return r;
    }
    plan.root->Open();
    Row row;
    if (stmt.explain_analyze) {
        while (plan.root->Next(&row)) ++r.affected;   // counted, not kept
        r.plan = plan.root->Explain(true);
        r.message = "EXPLAIN ANALYZE (" + std::to_string(r.affected) + " rows)";
        return r;
    }
    while (plan.root->Next(&row)) {
        if (policy_.max_result_rows > 0 && r.rows.size() >= policy_.max_result_rows) {
            r.truncated = true;   // stop pulling: the rest is not computed at all
            break;
        }
        r.rows.push_back(row);
    }
    r.affected = static_cast<std::int64_t>(r.rows.size());
    r.columns = plan.columns;
    r.message = "SELECT " + std::to_string(r.affected);
    return r;
}


QueryResult Session::RunInsert(const InsertStmt& s, const Statement& stmt, Transaction* txn) {
    TableInfo* table = ResolveTable(s.table, true);
    const Schema& schema = table->schema;

    // Target positions: the listed columns, or all in schema order.
    std::vector<std::size_t> targets;
    if (s.columns.empty()) {
        for (std::size_t i = 0; i < schema.NumColumns(); ++i) targets.push_back(i);
    } else {
        for (const std::string& c : s.columns) {
            std::optional<std::size_t> pos = schema.IndexOf(c);
            if (!pos) throw QueryError("table '" + s.table + "' has no column '" + c + "'");
            for (std::size_t t : targets) {
                if (t == *pos) throw QueryError("column '" + c + "' listed twice");
            }
            targets.push_back(*pos);
        }
    }

    // Values: constants (no columns in scope), computed now.
    Scope empty;
    std::vector<Row> rows;
    for (const auto& exprs : s.rows) {
        if (exprs.size() != targets.size()) {
            throw QueryError("INSERT has " + std::to_string(targets.size()) + " target columns but " +
                             std::to_string(exprs.size()) + " values");
        }
        Row row(schema.NumColumns(), Value::Null());
        for (std::size_t i = 0; i < exprs.size(); ++i) {
            BoundExprPtr e = Bind(*exprs[i], empty);
            if (e->is_bool) throw QueryError("expected a value, found the condition " + e->text);
            row[targets[i]] = Evaluate(*e, Row{});
        }
        std::string problem = schema.Validate(row);
        if (!problem.empty()) throw QueryError(problem);
        rows.push_back(std::move(row));
    }

    QueryResult r;
    if (stmt.explain && !stmt.explain_analyze) {
        r.plan = "Insert into " + s.table + "  (" + std::to_string(rows.size()) + " rows)\n";
        r.message = "EXPLAIN";
        return r;
    }
    if (policy_.max_rows_per_table > 0 &&
        db_->Stats()->Get(table).rows + static_cast<std::int64_t>(rows.size()) > policy_.max_rows_per_table) {
        throw QueryError("a table can hold at most " + std::to_string(policy_.max_rows_per_table) + " rows here");
    }
    auto start = Clock::now();
    for (const Row& row : rows) {
        CheckDeadline();
        tables_.Insert(txn, table, row);
    }
    db_->Stats()->NoteChange(table, static_cast<std::int64_t>(rows.size()));
    r.affected = static_cast<std::int64_t>(rows.size());
    r.message = "INSERT " + std::to_string(r.affected);
    if (stmt.explain_analyze) {
        r.plan = "Insert into " + s.table + "  (actual rows=" + std::to_string(r.affected) + " time=" +
                 std::to_string(std::chrono::duration<double, std::milli>(Clock::now() - start).count()) + " ms)\n";
    }
    return r;
}


QueryResult Session::RunDelete(const DeleteStmt& s, const Statement& stmt, Transaction* txn) {
    TableInfo* table = ResolveTable(s.table, true);
    Scope scope{{table->name, table, 0}};
    BoundExprPtr where = s.where ? BindCondition(*s.where, scope, "WHERE") : nullptr;

    ExecContext ctx{txn, &tables_, nullptr};   // the table is already resolved
    Planner planner(&ctx, db_->Catalog(), db_->Stats());
    ExecutorPtr access = planner.PlanTableAccess(table, where.get());
    QueryResult r;
    if (stmt.explain && !stmt.explain_analyze) {
        r.plan = "Delete from " + s.table + "\n" + access->Explain(false, 1);
        r.message = "EXPLAIN";
        return r;
    }

    // 1) Find all matching rows first, 2) then delete them. Deleting while
    //    scanning could make the scan see the table change under it.
    std::vector<RID> rids;
    access->Open();
    Row row;
    while (access->Next(&row)) rids.push_back(access->CurrentRid());
    for (RID rid : rids) {
        CheckDeadline();
        // Re-checked under the row's X lock: it may have changed since the
        // scan saw it (READ COMMITTED), or its slot may hold another row now.
        auto still = [&](const Row& current) { return where == nullptr || IsTrue(*where, current); };
        if (tables_.DeleteIf(txn, table, rid, still)) ++r.affected;
    }
    db_->Stats()->NoteChange(table, -r.affected);
    r.message = "DELETE " + std::to_string(r.affected);
    if (stmt.explain_analyze) r.plan = "Delete from " + s.table + "\n" + access->Explain(true, 1);
    return r;
}


QueryResult Session::RunUpdate(const UpdateStmt& s, const Statement& stmt, Transaction* txn) {
    TableInfo* table = ResolveTable(s.table, true);
    const Schema& schema = table->schema;
    Scope scope{{table->name, table, 0}};
    BoundExprPtr where = s.where ? BindCondition(*s.where, scope, "WHERE") : nullptr;

    std::vector<std::pair<std::size_t, BoundExprPtr>> sets;
    for (const auto& [col, expr] : s.assignments) {
        std::optional<std::size_t> pos = schema.IndexOf(col);
        if (!pos) throw QueryError("table '" + s.table + "' has no column '" + col + "'");
        for (const auto& existing : sets) {
            if (existing.first == *pos) throw QueryError("column '" + col + "' assigned twice");
        }
        BoundExprPtr e = Bind(*expr, scope);
        if (e->is_bool) throw QueryError("expected a value for '" + col + "', found the condition " + e->text);
        if (!e->is_null_literal && e->type != schema.At(*pos).type) {
            throw QueryError("column '" + col + "' is " + schema.At(*pos).TypeName() + ", got " + e->text);
        }
        sets.emplace_back(*pos, std::move(e));
    }

    ExecContext ctx{txn, &tables_, nullptr};   // the table is already resolved
    Planner planner(&ctx, db_->Catalog(), db_->Stats());
    ExecutorPtr access = planner.PlanTableAccess(table, where.get());
    QueryResult r;
    if (stmt.explain && !stmt.explain_analyze) {
        r.plan = "Update " + s.table + "\n" + access->Explain(false, 1);
        r.message = "EXPLAIN";
        return r;
    }

    // Find first, then change: an updated row (a new row, maybe further along
    // in the scan's order) must not be found and updated again (the
    // "Halloween problem").
    std::vector<RID> rids;
    access->Open();
    Row row;
    while (access->Next(&row)) rids.push_back(access->CurrentRid());
    for (RID rid : rids) {
        CheckDeadline();
        auto still = [&](const Row& current) { return where == nullptr || IsTrue(*where, current); };
        std::optional<Row> old = tables_.DeleteIf(txn, table, rid, still);
        if (!old) continue;
        // New values are computed from the row as it is now (locked), not as
        // the scan saw it: SET balance = balance - 10 must not lose updates.
        Row updated = *old;
        for (const auto& [pos, e] : sets) updated[pos] = Evaluate(*e, *old);
        std::string problem = schema.Validate(updated);
        if (!problem.empty()) throw QueryError(problem);
        tables_.Insert(txn, table, updated);
        ++r.affected;
    }
    db_->Stats()->NoteChange(table, r.affected);
    db_->Stats()->NoteChange(table, -r.affected);
    r.message = "UPDATE " + std::to_string(r.affected);
    if (stmt.explain_analyze) r.plan = "Update " + s.table + "\n" + access->Explain(true, 1);
    return r;
}

}  // namespace sql
}  // namespace minidb
