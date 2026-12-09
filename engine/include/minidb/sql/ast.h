#pragma once

// SQL abstract syntax tree (M6): what the parser produces. Names here are
// still just text; the binder (binder.h) resolves them against the catalog.
//
// Statements are alternatives of one std::variant (one struct per kind);
// expressions are a small tree of `Expr` nodes.

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "minidb/lock_types.h"   // IsolationLevel
#include "minidb/schema.h"

namespace minidb {
namespace sql {

// ---------------------------------------------------------------
// Expressions
// ---------------------------------------------------------------

enum class ExprKind {
    kLiteral,     // 42, 'text', NULL
    kColumn,      // name or table.name
    kCompare,     // left op right       (op: = != < <= > >=)
    kBetween,     // operand BETWEEN low AND high   (children: operand, low, high)
    kIsNull,      // operand IS [NOT] NULL          (negated = IS NOT NULL)
    kAnd,
    kOr,
    kNot,
    kArithmetic,  // left op right       (op: + - * /), integers only
    kNegate,      // -operand
};

struct Expr {
    ExprKind kind = ExprKind::kLiteral;
    std::string op;                          // kCompare, kArithmetic
    Value literal;                           // kLiteral
    std::string table;                       // kColumn: qualifier ("" if none)
    std::string column;                      // kColumn
    bool negated = false;                    // kIsNull: IS NOT NULL
    std::vector<std::unique_ptr<Expr>> children;
    int line = 1;                            // where it starts (for binder errors)
    int column_pos = 1;

    // SQL-like text, used by EXPLAIN: "age >= 30 AND city = 'pune'".
    std::string ToString() const;
};

using ExprPtr = std::unique_ptr<Expr>;


// ---------------------------------------------------------------
// Statements
// ---------------------------------------------------------------

struct CreateTableStmt {
    std::string table;
    std::vector<Column> columns;
};

struct CreateIndexStmt {
    std::string index;
    std::string table;
    std::vector<std::string> columns;
    bool unique = false;
};

struct DropTableStmt {
    std::string table;
};

struct InsertStmt {
    std::string table;
    std::vector<std::string> columns;             // empty: all, in schema order
    std::vector<std::vector<ExprPtr>> rows;       // VALUES (...), (...)
};

struct TableRef {
    std::string table;
    std::string alias;                            // "" if none
    std::string Name() const { return alias.empty() ? table : alias; }
};

struct SelectItem {
    ExprPtr expr;                                 // a column (or any expression)
};

struct OrderItem {
    ExprPtr expr;
    bool descending = false;
};

struct SelectStmt {
    bool star = false;                            // SELECT *
    bool count_star = false;                      // SELECT COUNT(*)
    std::vector<SelectItem> items;
    TableRef from;
    std::optional<TableRef> join;                 // [INNER] JOIN t2 ON condition
    ExprPtr join_on;
    ExprPtr where;
    std::vector<OrderItem> order_by;
    std::optional<std::int64_t> limit;
};

struct UpdateStmt {
    std::string table;
    std::vector<std::pair<std::string, ExprPtr>> assignments;
    ExprPtr where;
};

struct DeleteStmt {
    std::string table;
    ExprPtr where;
};

struct BeginStmt {
    std::optional<IsolationLevel> isolation;      // BEGIN [ISOLATION LEVEL ...]
};
struct CommitStmt {};
struct RollbackStmt {};

struct AnalyzeStmt {
    std::string table;                            // "" = all tables
};

using StatementBody = std::variant<CreateTableStmt, CreateIndexStmt, DropTableStmt, InsertStmt, SelectStmt,
                                   UpdateStmt, DeleteStmt, BeginStmt, CommitStmt, RollbackStmt, AnalyzeStmt>;

struct Statement {
    StatementBody body;
    bool explain = false;                         // EXPLAIN ...
    bool explain_analyze = false;                 // EXPLAIN ANALYZE ... (runs it)
};

}  // namespace sql
}  // namespace minidb
