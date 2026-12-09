#include "minidb/sql/expression.h"

#include <limits>

namespace minidb {
namespace sql {

namespace {

Value Bool(bool b) { return Value::Integer(b ? 1 : 0); }

// -1 / 0 / 1 for true / unknown ... encoded as: 1 true, 0 false, null unknown.
enum class Truth { kFalse, kTrue, kUnknown };

Truth ToTruth(const Value& v) {
    if (v.is_null) return Truth::kUnknown;
    return v.integer != 0 ? Truth::kTrue : Truth::kFalse;
}

Value FromTruth(Truth t) {
    if (t == Truth::kUnknown) return Value::Null();
    return Bool(t == Truth::kTrue);
}

bool CompareOp(const std::string& op, int c) {
    if (op == "=") return c == 0;
    if (op == "!=") return c != 0;
    if (op == "<") return c < 0;
    if (op == "<=") return c <= 0;
    if (op == ">") return c > 0;
    return c >= 0;   // ">="
}

}  // namespace


BoundExprPtr BoundExpr::Clone() const {
    auto e = std::make_unique<BoundExpr>();
    e->kind = kind;
    e->op = op;
    e->literal = literal;
    e->column = column;
    e->type = type;
    e->is_bool = is_bool;
    e->is_null_literal = is_null_literal;
    e->negated = negated;
    e->text = text;
    for (const auto& c : children) e->children.push_back(c->Clone());
    return e;
}


Value Evaluate(const BoundExpr& e, const Row& row) {
    switch (e.kind) {
        case ExprKind::kLiteral:
            return e.literal;
        case ExprKind::kColumn:
            return row.at(static_cast<std::size_t>(e.column));
        case ExprKind::kCompare: {
            Value a = Evaluate(*e.children[0], row);
            Value b = Evaluate(*e.children[1], row);
            if (a.is_null || b.is_null) return Value::Null();   // NULL = anything is UNKNOWN
            return Bool(CompareOp(e.op, CompareValues(a, b)));
        }
        case ExprKind::kBetween: {
            Value v = Evaluate(*e.children[0], row);
            Value lo = Evaluate(*e.children[1], row);
            Value hi = Evaluate(*e.children[2], row);
            // v BETWEEN lo AND hi  ==  v >= lo AND v <= hi  (with three-valued AND)
            Truth t1 = (v.is_null || lo.is_null) ? Truth::kUnknown
                                                 : (CompareValues(v, lo) >= 0 ? Truth::kTrue : Truth::kFalse);
            Truth t2 = (v.is_null || hi.is_null) ? Truth::kUnknown
                                                 : (CompareValues(v, hi) <= 0 ? Truth::kTrue : Truth::kFalse);
            if (t1 == Truth::kFalse || t2 == Truth::kFalse) return Bool(false);
            if (t1 == Truth::kUnknown || t2 == Truth::kUnknown) return Value::Null();
            return Bool(true);
        }
        case ExprKind::kIsNull: {
            bool is_null = Evaluate(*e.children[0], row).is_null;
            return Bool(e.negated ? !is_null : is_null);   // never UNKNOWN
        }
        case ExprKind::kAnd: {
            Truth a = ToTruth(Evaluate(*e.children[0], row));
            if (a == Truth::kFalse) return Bool(false);     // short-circuit
            Truth b = ToTruth(Evaluate(*e.children[1], row));
            if (b == Truth::kFalse) return Bool(false);
            return FromTruth((a == Truth::kTrue && b == Truth::kTrue) ? Truth::kTrue : Truth::kUnknown);
        }
        case ExprKind::kOr: {
            Truth a = ToTruth(Evaluate(*e.children[0], row));
            if (a == Truth::kTrue) return Bool(true);
            Truth b = ToTruth(Evaluate(*e.children[1], row));
            if (b == Truth::kTrue) return Bool(true);
            return FromTruth((a == Truth::kFalse && b == Truth::kFalse) ? Truth::kFalse : Truth::kUnknown);
        }
        case ExprKind::kNot: {
            Truth a = ToTruth(Evaluate(*e.children[0], row));
            if (a == Truth::kUnknown) return Value::Null();
            return Bool(a == Truth::kFalse);
        }
        case ExprKind::kNegate: {
            Value v = Evaluate(*e.children[0], row);
            if (v.is_null) return v;
            if (v.integer == std::numeric_limits<std::int64_t>::min()) throw QueryError("integer overflow");
            return Value::Integer(-v.integer);
        }
        case ExprKind::kArithmetic: {
            Value a = Evaluate(*e.children[0], row);
            Value b = Evaluate(*e.children[1], row);
            if (a.is_null || b.is_null) return Value::Null();
            std::int64_t r = 0;
            bool overflow = false;
            if (e.op == "+") {
                overflow = __builtin_add_overflow(a.integer, b.integer, &r);
            } else if (e.op == "-") {
                overflow = __builtin_sub_overflow(a.integer, b.integer, &r);
            } else if (e.op == "*") {
                overflow = __builtin_mul_overflow(a.integer, b.integer, &r);
            } else {
                if (b.integer == 0) throw QueryError("division by zero");
                if (a.integer == std::numeric_limits<std::int64_t>::min() && b.integer == -1) {
                    overflow = true;
                } else {
                    r = a.integer / b.integer;   // truncates toward zero, as in SQL
                }
            }
            if (overflow) throw QueryError("integer overflow in " + e.text);
            return Value::Integer(r);
        }
    }
    return Value::Null();
}


bool IsTrue(const BoundExpr& e, const Row& row) {
    Value v = Evaluate(e, row);
    return !v.is_null && v.integer != 0;
}


std::vector<const BoundExpr*> Conjuncts(const BoundExpr& e) {
    if (e.kind == ExprKind::kAnd) {
        std::vector<const BoundExpr*> out = Conjuncts(*e.children[0]);
        std::vector<const BoundExpr*> right = Conjuncts(*e.children[1]);
        out.insert(out.end(), right.begin(), right.end());
        return out;
    }
    return {&e};
}


BoundExprPtr AndAll(std::vector<BoundExprPtr> parts) {
    BoundExprPtr acc;
    for (auto& p : parts) {
        if (!acc) {
            acc = std::move(p);
            continue;
        }
        auto e = std::make_unique<BoundExpr>();
        e->kind = ExprKind::kAnd;
        e->is_bool = true;
        e->text = acc->text + " AND " + p->text;
        e->children.push_back(std::move(acc));
        e->children.push_back(std::move(p));
        acc = std::move(e);
    }
    return acc;
}

}  // namespace sql
}  // namespace minidb
