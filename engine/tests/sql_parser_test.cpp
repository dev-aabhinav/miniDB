// SQL lexer and parser (M6).

#include <gtest/gtest.h>

#include <limits>
#include <string>

#include "minidb/sql/parser.h"

namespace minidb {
namespace sql {
namespace {

// The message of the SqlError that parsing `text` throws ("" if none).
std::string ErrorOf(const std::string& text) {
    try {
        Parse(text);
    } catch (const SqlError& e) {
        return e.what();
    }
    return "";
}


TEST(SqlLexerTest, TokensPositionsCaseAndLiterals) {
    std::vector<Token> t = Tokenize("SeLeCt Name\n  FROM t -- comment\nWHERE s = 'it''s' AND n <> 42;");
    ASSERT_EQ(t.size(), 14u);   // 13 tokens + END
    EXPECT_TRUE(t[0].IsKeyword("select"));
    EXPECT_EQ(t[1].text, "name");                      // lowercased
    EXPECT_EQ(t[2].line, 2);                           // FROM on line 2
    EXPECT_EQ(t[2].column, 3);
    EXPECT_TRUE(t[4].IsKeyword("where"));              // the comment was skipped
    EXPECT_EQ(t[4].line, 3);
    EXPECT_EQ(t[7].type, TokenType::kString);
    EXPECT_EQ(t[7].text, "it's");                      // '' -> '
    EXPECT_TRUE(t[10].IsSymbol("!="));                 // <> is spelled !=
    EXPECT_EQ(t[11].integer, 42);
    EXPECT_EQ(t.back().type, TokenType::kEnd);
}


TEST(SqlLexerTest, BadInputIsReportedWithItsPosition) {
    try {
        Tokenize("SELECT 'abc");
        FAIL();
    } catch (const SqlError& e) {
        EXPECT_EQ(std::string(e.what()), "unterminated string at line 1, column 8");
        EXPECT_EQ(e.Column(), 8);
    }
    EXPECT_THROW(Tokenize("SELECT 99999999999999999999"), SqlError);
    EXPECT_THROW(Tokenize("SELECT # FROM t"), SqlError);
    EXPECT_THROW(Tokenize("SELECT 12abc"), SqlError);
}


TEST(SqlParserTest, CreateTableAndIndex) {
    Statement s = Parse("CREATE TABLE users (id INTEGER NOT NULL, name VARCHAR(32), age INT)");
    auto& ct = std::get<CreateTableStmt>(s.body);
    EXPECT_EQ(ct.table, "users");
    ASSERT_EQ(ct.columns.size(), 3u);
    EXPECT_EQ(ct.columns[0], Column::Integer("id", false));
    EXPECT_EQ(ct.columns[1], Column::Varchar("name", 32));
    EXPECT_EQ(ct.columns[2], Column::Integer("age"));

    Statement i = Parse("create unique index users_name on users (name, age);");
    auto& ci = std::get<CreateIndexStmt>(i.body);
    EXPECT_TRUE(ci.unique);
    EXPECT_EQ(ci.index, "users_name");
    EXPECT_EQ(ci.columns, (std::vector<std::string>{"name", "age"}));
}


TEST(SqlParserTest, InsertWithColumnsAndSeveralRows) {
    Statement s = Parse("INSERT INTO users (id, name) VALUES (1, 'ann'), (-2, NULL)");
    auto& ins = std::get<InsertStmt>(s.body);
    EXPECT_EQ(ins.columns, (std::vector<std::string>{"id", "name"}));
    ASSERT_EQ(ins.rows.size(), 2u);
    EXPECT_EQ(ins.rows[0][1]->literal, Value::Varchar("ann"));
    EXPECT_EQ(ins.rows[1][0]->literal, Value::Integer(-2));   // minus folded into the literal
    EXPECT_TRUE(ins.rows[1][1]->literal.is_null);
}


TEST(SqlParserTest, SelectWithEverything) {
    Statement s = Parse(
        "SELECT u.name, o.amount FROM users AS u JOIN orders o ON u.id = o.user_id "
        "WHERE o.amount BETWEEN 10 AND 20 AND u.city != 'pune' ORDER BY o.amount DESC, u.name LIMIT 5");
    auto& sel = std::get<SelectStmt>(s.body);
    ASSERT_EQ(sel.items.size(), 2u);
    EXPECT_EQ(sel.items[0].expr->ToString(), "u.name");
    EXPECT_EQ(sel.from.table, "users");
    EXPECT_EQ(sel.from.alias, "u");
    ASSERT_TRUE(sel.join.has_value());
    EXPECT_EQ(sel.join->Name(), "o");
    EXPECT_EQ(sel.join_on->ToString(), "u.id = o.user_id");
    EXPECT_EQ(sel.where->ToString(), "o.amount BETWEEN 10 AND 20 AND u.city != 'pune'");
    ASSERT_EQ(sel.order_by.size(), 2u);
    EXPECT_TRUE(sel.order_by[0].descending);
    EXPECT_FALSE(sel.order_by[1].descending);
    EXPECT_EQ(sel.limit, 5);

    EXPECT_TRUE(std::get<SelectStmt>(Parse("SELECT * FROM t").body).star);
    EXPECT_TRUE(std::get<SelectStmt>(Parse("SELECT COUNT(*) FROM t WHERE a IS NOT NULL").body).count_star);
}


// AND binds tighter than OR, comparison tighter than AND, * tighter than +.
// ToString puts parentheses exactly where the tree needs them.
TEST(SqlParserTest, PrecedenceAndParentheses) {
    auto where = [](const std::string& cond) {
        return std::get<SelectStmt>(Parse("SELECT * FROM t WHERE " + cond).body).where->ToString();
    };
    EXPECT_EQ(where("a = 1 OR b = 2 AND c = 3"), "a = 1 OR b = 2 AND c = 3");
    EXPECT_EQ(where("(a = 1 OR b = 2) AND c = 3"), "(a = 1 OR b = 2) AND c = 3");
    EXPECT_EQ(where("a + b * c > 10"), "a + b * c > 10");
    EXPECT_EQ(where("(a + b) * c > 10"), "(a + b) * c > 10");
    EXPECT_EQ(where("a - (b - c) = 0"), "a - (b - c) = 0");
    EXPECT_EQ(where("NOT a = 1 AND b IS NULL"), "NOT a = 1 AND b IS NULL");
    EXPECT_EQ(where("a NOT BETWEEN 1 AND 5"), "NOT a BETWEEN 1 AND 5");

    Statement s = Parse("SELECT * FROM t WHERE a = 1 OR b = 2 AND c = 3");
    const Expr& w = *std::get<SelectStmt>(s.body).where;
    EXPECT_EQ(w.kind, ExprKind::kOr);                     // OR at the top
    EXPECT_EQ(w.children[1]->kind, ExprKind::kAnd);
}


TEST(SqlParserTest, UpdateDeleteTransactionsAnalyzeExplain) {
    Statement us = Parse("UPDATE accounts SET balance = balance - 10, note = 'x' WHERE id = 3");
    auto& up = std::get<UpdateStmt>(us.body);
    ASSERT_EQ(up.assignments.size(), 2u);
    EXPECT_EQ(up.assignments[0].second->ToString(), "balance - 10");
    EXPECT_EQ(std::get<DeleteStmt>(Parse("DELETE FROM t").body).where, nullptr);

    Statement bs = Parse("BEGIN TRANSACTION ISOLATION LEVEL READ COMMITTED");
    auto& b = std::get<BeginStmt>(bs.body);
    EXPECT_EQ(b.isolation, IsolationLevel::kReadCommitted);
    EXPECT_FALSE(std::get<BeginStmt>(Parse("begin").body).isolation.has_value());
    EXPECT_TRUE(std::holds_alternative<CommitStmt>(Parse("COMMIT;").body));
    EXPECT_TRUE(std::holds_alternative<RollbackStmt>(Parse("ROLLBACK").body));
    EXPECT_EQ(std::get<AnalyzeStmt>(Parse("ANALYZE users").body).table, "users");

    Statement e = Parse("EXPLAIN ANALYZE SELECT * FROM t WHERE a = 1");
    EXPECT_TRUE(e.explain);
    EXPECT_TRUE(e.explain_analyze);
}


TEST(SqlParserTest, ExtremeIntegers) {
    auto lit = [](const std::string& text) {
        return std::get<InsertStmt>(Parse("INSERT INTO t VALUES (" + text + ")").body).rows[0][0]->literal;
    };
    EXPECT_EQ(lit("9223372036854775807"), Value::Integer(std::numeric_limits<std::int64_t>::max()));
    EXPECT_EQ(lit("-9223372036854775808"), Value::Integer(std::numeric_limits<std::int64_t>::min()));
    EXPECT_EQ(ErrorOf("INSERT INTO t VALUES (9223372036854775808)"),
              "integer literal too large at line 1, column 23");
}


// Messages users will see in the query console: what was expected, what
// was found, and where.
TEST(SqlParserTest, ErrorMessagesSayWhatAndWhere) {
    EXPECT_EQ(ErrorOf("SELECT * FROM"), "expected a table name, found end of input at line 1, column 14");
    EXPECT_EQ(ErrorOf("SELECT * FROM t WHERE"), "expected a value or column name, found end of input at line 1, column 22");
    EXPECT_EQ(ErrorOf("SELECT * FROM where"), "expected a table name, found keyword WHERE at line 1, column 15");
    EXPECT_EQ(ErrorOf("INSERT INTO t VALUES (1, 2"), "expected ')', found end of input at line 1, column 27");
    EXPECT_EQ(ErrorOf("CREATE TABLE t (a TEXT)"), "expected a column type (INTEGER or VARCHAR(n)), found 'text' at line 1, column 19");
    EXPECT_EQ(ErrorOf("CREATE TABLE t (a VARCHAR(0))"), "VARCHAR length must be 1..200 at line 1, column 27");
    EXPECT_EQ(ErrorOf("SELECT * FROM t WHERE a = 1 2"), "expected ';' or end of input, found 2 at line 1, column 29");
    EXPECT_EQ(ErrorOf("TRUNCATE t"),
              "expected a statement (SELECT, INSERT, UPDATE, DELETE, CREATE, DROP, BEGIN, COMMIT, ROLLBACK, "
              "ANALYZE, EXPLAIN), found 'truncate' at line 1, column 1");
    EXPECT_EQ(std::get<DropTableStmt>(Parse("DROP TABLE users;").body).table, "users");
    EXPECT_EQ(ErrorOf("EXPLAIN COMMIT"), "EXPLAIN works on SELECT, INSERT, UPDATE and DELETE at line 1, column 1");
    EXPECT_EQ(ErrorOf("SELECT a FROM t\nORDER a"), "expected BY, found 'a' at line 2, column 7");
}


TEST(SqlParserTest, ScriptsNeedSemicolonsBetweenStatements) {
    std::vector<Statement> s = ParseScript("BEGIN; INSERT INTO t VALUES (1); COMMIT;");
    ASSERT_EQ(s.size(), 3u);
    EXPECT_TRUE(std::holds_alternative<InsertStmt>(s[1].body));
    EXPECT_THROW(ParseScript("SELECT * FROM t SELECT * FROM u"), SqlError);   // 'select' is not an alias
    EXPECT_TRUE(ParseScript("  -- nothing here\n").empty());
}

}  // namespace
}  // namespace sql
}  // namespace minidb
