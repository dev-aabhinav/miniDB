#pragma once

// Bound expressions (M6): an Expr whose column names have been resolved to
// positions in the row it will be evaluated on, and whose types are checked.
//
// Evaluation follows SQL's three-valued logic. A comparison with NULL is
// neither true nor false but UNKNOWN; WHERE and ON keep a row only if the
// condition is TRUE.
//   UNKNOWN AND FALSE = FALSE      UNKNOWN AND TRUE = UNKNOWN
//   UNKNOWN OR TRUE   = TRUE       UNKNOWN OR FALSE = UNKNOWN
//   NOT UNKNOWN       = UNKNOWN
// Truth values are carried as Value: Integer(1) true, Integer(0) false,
// Null unknown.

#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "minidb/schema.h"
#include "minidb/sql/ast.h"

namespace minidb {
namespace sql {

// An error found while checking or running a query (unknown column, type
// mismatch, division by zero, ...). Unlike SqlError it is not about syntax.
class QueryError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct BoundExpr {
    ExprKind kind = ExprKind::kLiteral;
    std::string op;
    Value literal;
    int column = -1;          // kColumn: position in the input row
    TypeId type = TypeId::kInteger;
    bool is_bool = false;     // a condition (compare, between, is null, and/or/not)
    bool is_null_literal = false;
    bool negated = false;     // kIsNull
    std::string text;         // SQL text for EXPLAIN, with qualified column names
    std::vector<std::unique_ptr<BoundExpr>> children;

    // Deep copy (plans copy predicates into several places).
    std::unique_ptr<BoundExpr> Clone() const;
};

using BoundExprPtr = std::unique_ptr<BoundExpr>;

// Evaluates `e` on `row`. Throws QueryError on integer overflow or division by zero.
Value Evaluate(const BoundExpr& e, const Row& row);

// True only if `e` (a condition) evaluates to TRUE on `row` (not FALSE, not UNKNOWN).
bool IsTrue(const BoundExpr& e, const Row& row);

// Splits a condition into its top-level AND parts: (a AND b) AND c -> [a, b, c].
std::vector<const BoundExpr*> Conjuncts(const BoundExpr& e);

// Joins parts back with AND (nullptr for none).
BoundExprPtr AndAll(std::vector<BoundExprPtr> parts);

}  // namespace sql
}  // namespace minidb
