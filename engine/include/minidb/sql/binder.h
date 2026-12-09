#pragma once

// Binder (M6): checks a parsed expression against the tables in scope and
// turns it into a BoundExpr.
//
//   SELECT u.name FROM users u JOIN orders o ON u.id = o.user_id
//
// The scope lists the tables of the query in FROM order with the offset of
// their columns in the combined row: users at 0, orders at users' column
// count. `u.id` binds to position 0, `o.user_id` to (offset of orders) +
// (position of user_id). A bare column name must belong to exactly one table.
//
// Type rules: comparisons need two values of the same type (NULL fits any),
// arithmetic needs INTEGERs, AND/OR/NOT need conditions, WHERE / ON must be
// conditions. Errors are QueryError with the position the parser recorded.

#include <string>
#include <vector>

#include "minidb/catalog.h"
#include "minidb/sql/ast.h"
#include "minidb/sql/expression.h"

namespace minidb {
namespace sql {

struct ScopeTable {
    std::string name;          // alias, or the table name if no alias
    TableInfo* table = nullptr;
    int offset = 0;            // position of its first column in the combined row
};

using Scope = std::vector<ScopeTable>;

// Binds `e` in `scope`. Throws QueryError.
BoundExprPtr Bind(const Expr& e, const Scope& scope);

// Binds a WHERE / ON clause: must be a condition.
BoundExprPtr BindCondition(const Expr& e, const Scope& scope, const char* clause);

// Positions (in the combined row) of every column `e` reads.
void ColumnsUsed(const BoundExpr& e, std::vector<int>* out);

// A copy of `e` whose column positions are shifted by -offset: turns an
// expression on the combined row into one on a single table's row.
BoundExprPtr Rebase(const BoundExpr& e, int offset);

}  // namespace sql
}  // namespace minidb
