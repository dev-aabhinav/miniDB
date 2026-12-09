#include "minidb/sql/parser.h"

#include <cctype>
#include <limits>
#include <set>

namespace minidb {
namespace sql {

namespace {

// Words that cannot be used as table, column or index names.
const std::set<std::string>& Reserved() {
    static const std::set<std::string> words = {
        "select", "from", "where", "insert", "into", "values", "update", "set", "delete", "create", "table",
        "index", "unique", "on", "and", "or", "not", "null", "is", "between", "order", "by", "asc", "desc",
        "limit", "join", "inner", "as", "explain", "analyze", "begin", "commit", "rollback", "count",
        "integer", "int", "varchar", "transaction", "isolation", "level", "drop"};
    return words;
}

// A binary expression is reported at the start of its left operand
// ("age + 1" at 'age', not at '+'): that is where the reader's eye goes.
void StartAtFirstChild(Expr* e) {
    e->line = e->children[0]->line;
    e->column_pos = e->children[0]->column_pos;
}

class Parser {
public:
    explicit Parser(std::vector<Token> tokens) : t_(std::move(tokens)) {}

    Statement ParseStatement() {
        Statement stmt;
        if (Accept("explain")) {
            stmt.explain = true;
            stmt.explain_analyze = Accept("analyze");
        }
        stmt.body = ParseBody();
        if (stmt.explain && !std::holds_alternative<SelectStmt>(stmt.body) &&
            !std::holds_alternative<UpdateStmt>(stmt.body) && !std::holds_alternative<DeleteStmt>(stmt.body) &&
            !std::holds_alternative<InsertStmt>(stmt.body)) {
            throw SqlError("EXPLAIN works on SELECT, INSERT, UPDATE and DELETE", t_[0].line, t_[0].column);
        }
        last_had_semicolon_ = AcceptSymbol(";");
        return stmt;
    }

    bool AtEnd() const { return Peek().type == TokenType::kEnd; }
    bool LastHadSemicolon() const { return last_had_semicolon_; }

    // Anything left after a statement is an error ("SELECT * FROM t 42").
    void ExpectEnd() const {
        if (!AtEnd()) Fail(last_had_semicolon_ ? "end of input" : "';' or end of input");
    }

private:
    // ---- token helpers ----
    const Token& Peek(std::size_t ahead = 0) const {
        std::size_t i = pos_ + ahead;
        return i < t_.size() ? t_[i] : t_.back();
    }
    const Token& Next() {
        const Token& tok = Peek();
        if (pos_ < t_.size() - 1) ++pos_;
        return tok;
    }
    [[noreturn]] void Fail(const std::string& expected) const {
        throw SqlError("expected " + expected + ", found " + Peek().Describe(), Peek().line, Peek().column);
    }
    bool Accept(std::string_view keyword) {
        if (Peek().IsKeyword(keyword)) {
            Next();
            return true;
        }
        return false;
    }
    bool AcceptSymbol(std::string_view s) {
        if (Peek().IsSymbol(s)) {
            Next();
            return true;
        }
        return false;
    }
    void Expect(std::string_view keyword) {
        if (!Accept(keyword)) Fail(ToUpper(keyword));
    }
    void ExpectSymbol(std::string_view s) {
        if (!AcceptSymbol(s)) Fail("'" + std::string(s) + "'");
    }
    static std::string ToUpper(std::string_view s) {
        std::string out(s);
        for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        return out;
    }
    std::string ExpectName(const std::string& what) {
        const Token& tok = Peek();
        if (tok.type != TokenType::kIdent) Fail(what);
        if (Reserved().count(tok.text)) {
            throw SqlError("expected " + what + ", found keyword " + ToUpper(tok.text), tok.line, tok.column);
        }
        return Next().text;
    }
    std::int64_t ExpectInteger(const std::string& what) {
        if (Peek().type != TokenType::kInteger || Peek().integer < 0) Fail(what);
        return Next().integer;
    }

    // ---- statements ----
    StatementBody ParseBody() {
        const Token& tok = Peek();
        if (Accept("create")) {
            bool unique = Accept("unique");
            if (Accept("index")) return ParseCreateIndex(unique);
            if (unique) Fail("INDEX");
            Expect("table");
            return ParseCreateTable();
        }
        if (Accept("drop")) {
            Expect("table");
            return DropTableStmt{ExpectName("a table name")};
        }
        if (Accept("insert")) return ParseInsert();
        if (Accept("select")) return ParseSelect();
        if (Accept("update")) return ParseUpdate();
        if (Accept("delete")) return ParseDelete();
        if (Accept("begin")) {
            Accept("transaction");
            BeginStmt b;
            if (Accept("isolation")) {
                Expect("level");
                b.isolation = ParseIsolationLevel();
            }
            return b;
        }
        if (Accept("commit")) return CommitStmt{};
        if (Accept("rollback")) return RollbackStmt{};
        if (Accept("analyze")) {
            AnalyzeStmt a;
            if (Peek().type == TokenType::kIdent) a.table = ExpectName("a table name");
            return a;
        }
        (void)tok;
        Fail("a statement (SELECT, INSERT, UPDATE, DELETE, CREATE, DROP, BEGIN, COMMIT, ROLLBACK, ANALYZE, EXPLAIN)");
    }

    IsolationLevel ParseIsolationLevel() {
        if (Accept("serializable")) return IsolationLevel::kSerializable;
        if (Accept("read")) {
            if (Accept("committed")) return IsolationLevel::kReadCommitted;
            if (Accept("uncommitted")) return IsolationLevel::kReadUncommitted;
            Fail("COMMITTED or UNCOMMITTED");
        }
        Fail("SERIALIZABLE, READ COMMITTED or READ UNCOMMITTED");
    }

    CreateTableStmt ParseCreateTable() {
        CreateTableStmt s;
        s.table = ExpectName("a table name");
        ExpectSymbol("(");
        do {
            Column c;
            c.name = ExpectName("a column name");
            if (Accept("integer") || Accept("int")) {
                c.type = TypeId::kInteger;
            } else if (Accept("varchar")) {
                c.type = TypeId::kVarchar;
                ExpectSymbol("(");
                const Token& len = Peek();
                std::int64_t n = ExpectInteger("a length");
                if (n < 1 || n > kMaxVarcharLength) {
                    throw SqlError("VARCHAR length must be 1.." + std::to_string(kMaxVarcharLength), len.line,
                                   len.column);
                }
                c.length = static_cast<std::uint16_t>(n);
                ExpectSymbol(")");
            } else {
                Fail("a column type (INTEGER or VARCHAR(n))");
            }
            if (Accept("not")) {
                Expect("null");
                c.nullable = false;
            }
            s.columns.push_back(c);
        } while (AcceptSymbol(","));
        ExpectSymbol(")");
        return s;
    }

    CreateIndexStmt ParseCreateIndex(bool unique) {
        CreateIndexStmt s;
        s.unique = unique;
        s.index = ExpectName("an index name");
        Expect("on");
        s.table = ExpectName("a table name");
        ExpectSymbol("(");
        do {
            s.columns.push_back(ExpectName("a column name"));
        } while (AcceptSymbol(","));
        ExpectSymbol(")");
        return s;
    }

    InsertStmt ParseInsert() {
        InsertStmt s;
        Expect("into");
        s.table = ExpectName("a table name");
        if (AcceptSymbol("(")) {
            do {
                s.columns.push_back(ExpectName("a column name"));
            } while (AcceptSymbol(","));
            ExpectSymbol(")");
        }
        Expect("values");
        do {
            ExpectSymbol("(");
            std::vector<ExprPtr> row;
            do {
                row.push_back(ParseExpr());
            } while (AcceptSymbol(","));
            ExpectSymbol(")");
            s.rows.push_back(std::move(row));
        } while (AcceptSymbol(","));
        return s;
    }

    TableRef ParseTableRef() {
        TableRef r;
        r.table = ExpectName("a table name");
        if (Accept("as")) {
            r.alias = ExpectName("an alias");
        } else if (Peek().type == TokenType::kIdent && !Reserved().count(Peek().text)) {
            r.alias = Next().text;
        }
        return r;
    }

    SelectStmt ParseSelect() {
        SelectStmt s;
        if (AcceptSymbol("*")) {
            s.star = true;
        } else if (Peek().IsKeyword("count") && Peek(1).IsSymbol("(")) {
            Next();
            Next();
            ExpectSymbol("*");
            ExpectSymbol(")");
            s.count_star = true;
        } else {
            do {
                s.items.push_back(SelectItem{ParseExpr()});
            } while (AcceptSymbol(","));
        }
        Expect("from");
        s.from = ParseTableRef();
        if (Accept("inner")) {
            Expect("join");
            s.join = ParseTableRef();
            Expect("on");
            s.join_on = ParseExpr();
        } else if (Accept("join")) {
            s.join = ParseTableRef();
            Expect("on");
            s.join_on = ParseExpr();
        }
        if (Accept("where")) s.where = ParseExpr();
        if (Accept("order")) {
            Expect("by");
            do {
                OrderItem item;
                item.expr = ParseExpr();
                if (Accept("desc")) {
                    item.descending = true;
                } else {
                    Accept("asc");
                }
                s.order_by.push_back(std::move(item));
            } while (AcceptSymbol(","));
        }
        if (Accept("limit")) s.limit = ExpectInteger("a row count");
        return s;
    }

    UpdateStmt ParseUpdate() {
        UpdateStmt s;
        s.table = ExpectName("a table name");
        Expect("set");
        do {
            std::string col = ExpectName("a column name");
            ExpectSymbol("=");
            s.assignments.emplace_back(col, ParseExpr());
        } while (AcceptSymbol(","));
        if (Accept("where")) s.where = ParseExpr();
        return s;
    }

    DeleteStmt ParseDelete() {
        DeleteStmt s;
        Expect("from");
        s.table = ExpectName("a table name");
        if (Accept("where")) s.where = ParseExpr();
        return s;
    }

    // ---- expressions ----
    ExprPtr Make(ExprKind kind, const Token& at) {
        auto e = std::make_unique<Expr>();
        e->kind = kind;
        e->line = at.line;
        e->column_pos = at.column;
        return e;
    }

    ExprPtr ParseExpr() {
        ExprPtr left = ParseAnd();
        while (Peek().IsKeyword("or")) {
            const Token& at = Next();
            ExprPtr e = Make(ExprKind::kOr, at);
            e->children.push_back(std::move(left));
            StartAtFirstChild(e.get());
            e->children.push_back(ParseAnd());
            left = std::move(e);
        }
        return left;
    }

    ExprPtr ParseAnd() {
        ExprPtr left = ParseNot();
        while (Peek().IsKeyword("and")) {
            const Token& at = Next();
            ExprPtr e = Make(ExprKind::kAnd, at);
            e->children.push_back(std::move(left));
            StartAtFirstChild(e.get());
            e->children.push_back(ParseNot());
            left = std::move(e);
        }
        return left;
    }

    ExprPtr ParseNot() {
        if (Peek().IsKeyword("not")) {
            const Token& at = Next();
            ExprPtr e = Make(ExprKind::kNot, at);
            e->children.push_back(ParseNot());
            return e;
        }
        return ParsePredicate();
    }

    ExprPtr ParsePredicate() {
        ExprPtr left = ParseSum();
        const Token& at = Peek();
        static const std::set<std::string> kCompare = {"=", "!=", "<", "<=", ">", ">="};
        if (at.type == TokenType::kSymbol && kCompare.count(at.text)) {
            Next();
            ExprPtr e = Make(ExprKind::kCompare, at);
            e->op = at.text;
            e->children.push_back(std::move(left));
            StartAtFirstChild(e.get());
            e->children.push_back(ParseSum());
            return e;
        }
        bool negate = false;
        if (at.IsKeyword("not") && Peek(1).IsKeyword("between")) {
            Next();
            negate = true;
        }
        if (Accept("between")) {
            ExprPtr e = Make(ExprKind::kBetween, at);
            e->children.push_back(std::move(left));
            StartAtFirstChild(e.get());
            e->children.push_back(ParseSum());
            Expect("and");
            e->children.push_back(ParseSum());
            if (!negate) return e;
            ExprPtr n = Make(ExprKind::kNot, at);
            n->children.push_back(std::move(e));
            return n;
        }
        if (Accept("is")) {
            ExprPtr e = Make(ExprKind::kIsNull, at);
            e->negated = Accept("not");
            Expect("null");
            e->children.push_back(std::move(left));
            StartAtFirstChild(e.get());
            return e;
        }
        return left;
    }

    ExprPtr ParseSum() {
        ExprPtr left = ParseProduct();
        while (Peek().IsSymbol("+") || Peek().IsSymbol("-")) {
            const Token& at = Next();
            ExprPtr e = Make(ExprKind::kArithmetic, at);
            e->op = at.text;
            e->children.push_back(std::move(left));
            StartAtFirstChild(e.get());
            e->children.push_back(ParseProduct());
            left = std::move(e);
        }
        return left;
    }

    ExprPtr ParseProduct() {
        ExprPtr left = ParseUnary();
        while (Peek().IsSymbol("*") || Peek().IsSymbol("/")) {
            const Token& at = Next();
            ExprPtr e = Make(ExprKind::kArithmetic, at);
            e->op = at.text;
            e->children.push_back(std::move(left));
            StartAtFirstChild(e.get());
            e->children.push_back(ParseUnary());
            left = std::move(e);
        }
        return left;
    }

    ExprPtr ParseUnary() {
        if (Peek().IsSymbol("-")) {
            const Token& at = Next();
            // -<integer literal> folds into a literal: this is how INT64_MIN
            // (whose digits alone do not fit) is written.
            if (Peek().type == TokenType::kInteger) {
                const Token& num = Next();
                ExprPtr e = Make(ExprKind::kLiteral, at);
                e->literal = Value::Integer(static_cast<std::int64_t>(0ULL - static_cast<std::uint64_t>(num.integer)));
                return e;
            }
            ExprPtr e = Make(ExprKind::kNegate, at);
            e->children.push_back(ParseUnary());
            return e;
        }
        return ParsePrimary();
    }

    ExprPtr ParsePrimary() {
        const Token& at = Peek();
        if (at.type == TokenType::kInteger) {
            Next();
            if (at.integer < 0) {   // 2^63 without a minus sign
                throw SqlError("integer literal too large", at.line, at.column);
            }
            ExprPtr e = Make(ExprKind::kLiteral, at);
            e->literal = Value::Integer(at.integer);
            return e;
        }
        if (at.type == TokenType::kString) {
            Next();
            ExprPtr e = Make(ExprKind::kLiteral, at);
            e->literal = Value::Varchar(at.text);
            return e;
        }
        if (at.IsKeyword("null")) {
            Next();
            ExprPtr e = Make(ExprKind::kLiteral, at);
            e->literal = Value::Null();
            return e;
        }
        if (AcceptSymbol("(")) {
            ExprPtr e = ParseExpr();
            ExpectSymbol(")");
            return e;
        }
        if (at.type == TokenType::kIdent) {
            std::string first = ExpectName("a column name");
            ExprPtr e = Make(ExprKind::kColumn, at);
            if (AcceptSymbol(".")) {
                e->table = first;
                e->column = ExpectName("a column name");
            } else {
                e->column = first;
            }
            return e;
        }
        Fail("a value or column name");
    }

    std::vector<Token> t_;
    std::size_t pos_ = 0;
    bool last_had_semicolon_ = false;
};

int Precedence(const Expr& e) {
    switch (e.kind) {
        case ExprKind::kOr: return 1;
        case ExprKind::kAnd: return 2;
        case ExprKind::kNot: return 3;
        case ExprKind::kCompare:
        case ExprKind::kBetween:
        case ExprKind::kIsNull: return 4;
        case ExprKind::kArithmetic: return (e.op == "+" || e.op == "-") ? 5 : 6;
        case ExprKind::kNegate: return 7;
        default: return 8;
    }
}

}  // namespace


std::string Expr::ToString() const {
    // Parentheses only where needed to keep the same meaning.
    auto child = [&](std::size_t i, bool right_side = false) {
        const Expr& c = *children[i];
        bool paren = Precedence(c) < Precedence(*this) ||
                     (right_side && Precedence(c) == Precedence(*this) && kind == ExprKind::kArithmetic);
        return paren ? "(" + c.ToString() + ")" : c.ToString();
    };
    switch (kind) {
        case ExprKind::kLiteral: return literal.ToString();
        case ExprKind::kColumn: return table.empty() ? column : table + "." + column;
        case ExprKind::kCompare:
        case ExprKind::kArithmetic: return child(0) + " " + op + " " + child(1, true);
        case ExprKind::kBetween: return child(0) + " BETWEEN " + child(1) + " AND " + child(2);
        case ExprKind::kIsNull: return child(0) + (negated ? " IS NOT NULL" : " IS NULL");
        case ExprKind::kAnd: return child(0) + " AND " + child(1);
        case ExprKind::kOr: return child(0) + " OR " + child(1);
        case ExprKind::kNot: return "NOT " + child(0);
        case ExprKind::kNegate: return "-" + child(0);
    }
    return "?";
}


Statement Parse(std::string_view text) {
    Parser p(Tokenize(text));
    Statement s = p.ParseStatement();
    p.ExpectEnd();
    return s;
}


std::vector<Statement> ParseScript(std::string_view text) {
    Parser p(Tokenize(text));
    std::vector<Statement> out;
    while (!p.AtEnd()) {
        out.push_back(p.ParseStatement());
        if (!p.LastHadSemicolon()) {
            p.ExpectEnd();   // statements in a script are separated by ';'
        }
    }
    return out;
}

}  // namespace sql
}  // namespace minidb
