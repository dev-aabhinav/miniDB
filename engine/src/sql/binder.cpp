#include "minidb/sql/binder.h"

namespace minidb {
namespace sql {

namespace {

[[noreturn]] void Fail(const Expr& at, const std::string& message) {
    throw QueryError(message + " at line " + std::to_string(at.line) + ", column " + std::to_string(at.column_pos));
}

std::string TypeName(TypeId t) { return t == TypeId::kInteger ? "INTEGER" : "VARCHAR"; }

BoundExprPtr BindColumn(const Expr& e, const Scope& scope) {
    auto out = std::make_unique<BoundExpr>();
    out->kind = ExprKind::kColumn;
    std::vector<std::string> matches;
    for (const ScopeTable& t : scope) {
        if (!e.table.empty() && e.table != t.name) continue;
        std::optional<std::size_t> pos = t.table->schema.IndexOf(e.column);
        if (!pos) continue;
        matches.push_back(t.name + "." + e.column);
        out->column = t.offset + static_cast<int>(*pos);
        out->type = t.table->schema.At(*pos).type;
    }
    if (!e.table.empty()) {
        bool known = false;
        for (const ScopeTable& t : scope) known = known || t.name == e.table;
        if (!known) Fail(e, "unknown table or alias '" + e.table + "'");
    }
    if (matches.empty()) Fail(e, "unknown column '" + e.ToString() + "'");
    if (matches.size() > 1) Fail(e, "column '" + e.column + "' is ambiguous (" + matches[0] + ", " + matches[1] + ")");
    out->text = scope.size() > 1 ? matches[0] : e.column;
    return out;
}

void RequireValue(const Expr& at, const BoundExpr& b) {
    if (b.is_bool) Fail(at, "expected a value, found the condition " + b.text);
}

void RequireCondition(const Expr& at, const BoundExpr& b) {
    if (!b.is_bool) Fail(at, "expected a condition, found " + b.text);
}

// Two values compared or ranged: same type unless one is a NULL literal.
void RequireSameType(const Expr& at, const BoundExpr& a, const BoundExpr& b) {
    if (a.is_null_literal || b.is_null_literal) return;
    if (a.type != b.type) {
        Fail(at, "cannot compare " + TypeName(a.type) + " " + a.text + " with " + TypeName(b.type) + " " + b.text);
    }
}

}  // namespace


BoundExprPtr Bind(const Expr& e, const Scope& scope) {
    BoundExprPtr out;
    switch (e.kind) {
        case ExprKind::kLiteral:
            out = std::make_unique<BoundExpr>();
            out->kind = ExprKind::kLiteral;
            out->literal = e.literal;
            out->type = e.literal.is_null ? TypeId::kInteger : e.literal.type;
            out->is_null_literal = e.literal.is_null;
            break;
        case ExprKind::kColumn:
            out = BindColumn(e, scope);
            break;
        default: {
            out = std::make_unique<BoundExpr>();
            out->kind = e.kind;
            out->op = e.op;
            out->negated = e.negated;
            for (const auto& c : e.children) out->children.push_back(Bind(*c, scope));
            auto& ch = out->children;
            switch (e.kind) {
                case ExprKind::kCompare:
                    RequireValue(*e.children[0], *ch[0]);
                    RequireValue(*e.children[1], *ch[1]);
                    RequireSameType(e, *ch[0], *ch[1]);
                    out->is_bool = true;
                    break;
                case ExprKind::kBetween:
                    for (int i = 0; i < 3; ++i) RequireValue(*e.children[i], *ch[i]);
                    RequireSameType(e, *ch[0], *ch[1]);
                    RequireSameType(e, *ch[0], *ch[2]);
                    out->is_bool = true;
                    break;
                case ExprKind::kIsNull:
                    RequireValue(*e.children[0], *ch[0]);
                    out->is_bool = true;
                    break;
                case ExprKind::kAnd:
                case ExprKind::kOr:
                case ExprKind::kNot:
                    for (std::size_t i = 0; i < ch.size(); ++i) RequireCondition(*e.children[i], *ch[i]);
                    out->is_bool = true;
                    break;
                case ExprKind::kArithmetic:
                case ExprKind::kNegate:
                    for (std::size_t i = 0; i < ch.size(); ++i) {
                        RequireValue(*e.children[i], *ch[i]);
                        if (!ch[i]->is_null_literal && ch[i]->type != TypeId::kInteger) {
                            Fail(*e.children[i], "arithmetic needs INTEGER values, found " + ch[i]->text);
                        }
                    }
                    out->type = TypeId::kInteger;
                    break;
                default:
                    break;
            }
        }
    }
    if (out->text.empty()) {
        // Rebuild the text from bound children so columns read as qualified
        // names in a join; leaves keep the user's spelling.
        out->text = e.ToString();
        if (e.kind != ExprKind::kLiteral && e.kind != ExprKind::kColumn && scope.size() > 1) {
            std::string t;
            auto& c = out->children;
            switch (e.kind) {
                case ExprKind::kCompare:
                case ExprKind::kArithmetic: t = c[0]->text + " " + e.op + " " + c[1]->text; break;
                case ExprKind::kBetween: t = c[0]->text + " BETWEEN " + c[1]->text + " AND " + c[2]->text; break;
                case ExprKind::kIsNull: t = c[0]->text + (e.negated ? " IS NOT NULL" : " IS NULL"); break;
                case ExprKind::kAnd: t = c[0]->text + " AND " + c[1]->text; break;
                case ExprKind::kOr: t = "(" + c[0]->text + " OR " + c[1]->text + ")"; break;
                case ExprKind::kNot: t = "NOT " + c[0]->text; break;
                case ExprKind::kNegate: t = "-" + c[0]->text; break;
                default: break;
            }
            if (!t.empty()) out->text = t;
        }
    }
    return out;
}


BoundExprPtr BindCondition(const Expr& e, const Scope& scope, const char* clause) {
    BoundExprPtr b = Bind(e, scope);
    if (!b->is_bool) Fail(e, std::string(clause) + " needs a condition, found " + b->text);
    return b;
}


void ColumnsUsed(const BoundExpr& e, std::vector<int>* out) {
    if (e.kind == ExprKind::kColumn) out->push_back(e.column);
    for (const auto& c : e.children) ColumnsUsed(*c, out);
}


BoundExprPtr Rebase(const BoundExpr& e, int offset) {
    BoundExprPtr copy = e.Clone();
    std::vector<BoundExpr*> stack{copy.get()};
    while (!stack.empty()) {
        BoundExpr* n = stack.back();
        stack.pop_back();
        if (n->kind == ExprKind::kColumn) n->column -= offset;
        for (auto& c : n->children) stack.push_back(c.get());
    }
    return copy;
}

}  // namespace sql
}  // namespace minidb
