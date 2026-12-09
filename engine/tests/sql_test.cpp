// SQL end to end through Session (M6): statements, NULL semantics,
// transactions, errors, plans.

#include <gtest/gtest.h>

#include <unistd.h>

#include <atomic>
#include <random>
#include <thread>

#include "crash_workload.h"
#include "minidb/database.h"
#include "minidb/sql/session.h"
#include "table_test_util.h"

namespace minidb {
namespace sql {
namespace {

using crashtest::RemoveDatabaseFiles;

class SqlTest : public ::testing::Test {
protected:
    void SetUp() override {
        prefix_ = "sql_test_" + std::to_string(::getpid()) + "_" +
                  ::testing::UnitTest::GetInstance()->current_test_info()->name();
        RemoveDatabaseFiles(prefix_);
        DatabaseOptions o;
        o.pool_frames = 256;
        o.deadlock_detection_interval = std::chrono::milliseconds(5);
        db_ = std::make_unique<Database>(prefix_, o);
        s_ = std::make_unique<Session>(db_.get());
    }
    void TearDown() override {
        s_.reset();
        db_.reset();
        RemoveDatabaseFiles(prefix_);
    }

    // Runs a statement that must succeed.
    QueryResult Ok(const std::string& sql) {
        QueryResult r = s_->Execute(sql);
        EXPECT_TRUE(r.ok) << sql << "\n  -> " << r.error;
        return r;
    }
    // Runs a statement that must fail; returns the message.
    std::string Err(const std::string& sql) {
        QueryResult r = s_->Execute(sql);
        EXPECT_FALSE(r.ok) << sql;
        return r.error;
    }
    // The rows of a query as text, one line per row: "1|'ann'|NULL".
    std::vector<std::string> Rows(const std::string& sql) {
        QueryResult r = Ok(sql);
        std::vector<std::string> out;
        for (const Row& row : r.rows) {
            std::string line;
            for (std::size_t i = 0; i < row.size(); ++i) line += (i ? "|" : "") + row[i].ToString();
            out.push_back(line);
        }
        return out;
    }
    void Users() {
        Ok("CREATE TABLE users (id INTEGER NOT NULL, name VARCHAR(20), city VARCHAR(10), age INTEGER)");
        Ok("CREATE UNIQUE INDEX users_id ON users (id)");
        Ok("CREATE INDEX users_city_age ON users (city, age)");
        Ok("INSERT INTO users VALUES (1, 'ann', 'pune', 31), (2, 'bo', 'delhi', 25), (3, 'cy', 'pune', 40),"
           " (4, NULL, 'pune', NULL), (5, 'di', NULL, 25)");
    }

    using V = std::vector<std::string>;
    std::string prefix_;
    std::unique_ptr<Database> db_;
    std::unique_ptr<Session> s_;
};


TEST_F(SqlTest, SelectWhereOrderLimitCount) {
    Users();
    EXPECT_EQ(Rows("SELECT id FROM users WHERE city = 'pune' ORDER BY id"), (V{"1", "3", "4"}));
    EXPECT_EQ(Rows("SELECT name, age FROM users WHERE age >= 25 AND age < 40 ORDER BY age DESC, name"),
              (V{"'ann'|31", "'bo'|25", "'di'|25"}));
    EXPECT_EQ(Rows("SELECT id FROM users WHERE age BETWEEN 26 AND 40 OR name = 'bo' ORDER BY id"), (V{"1", "2", "3"}));
    EXPECT_EQ(Rows("SELECT id FROM users ORDER BY age, id"), (V{"4", "2", "5", "1", "3"}));   // NULL first
    EXPECT_EQ(Rows("SELECT id FROM users ORDER BY age DESC, id LIMIT 2"), (V{"3", "1"}));     // NULL last
    EXPECT_EQ(Rows("SELECT COUNT(*) FROM users WHERE city = 'pune'"), (V{"3"}));
    EXPECT_EQ(Rows("SELECT COUNT(*) FROM users WHERE id > 100"), (V{"0"}));
    EXPECT_EQ(Rows("SELECT id, age * 2 + 1 FROM users WHERE id = 1"), (V{"1|63"}));
    QueryResult r = Ok("SELECT * FROM users WHERE id = 2");
    EXPECT_EQ(r.columns, (V{"id", "name", "city", "age"}));
    EXPECT_EQ(r.message, "SELECT 1");
}


// Three-valued logic: comparisons with NULL are UNKNOWN, and WHERE keeps
// only TRUE rows.
TEST_F(SqlTest, NullSemantics) {
    Users();
    EXPECT_EQ(Rows("SELECT id FROM users WHERE age = NULL"), V{});
    EXPECT_EQ(Rows("SELECT id FROM users WHERE age != 31 ORDER BY id"), (V{"2", "3", "5"}));   // not 4: NULL != 31 is UNKNOWN
    EXPECT_EQ(Rows("SELECT id FROM users WHERE NOT age = 31 ORDER BY id"), (V{"2", "3", "5"}));
    EXPECT_EQ(Rows("SELECT id FROM users WHERE age IS NULL OR city IS NULL ORDER BY id"), (V{"4", "5"}));
    EXPECT_EQ(Rows("SELECT id FROM users WHERE age > 30 OR city = 'pune' ORDER BY id"), (V{"1", "3", "4"}));   // UNKNOWN OR TRUE
    EXPECT_EQ(Rows("SELECT id FROM users WHERE NOT (age > 30 AND city = 'pune') ORDER BY id"), (V{"2", "5"}));
    EXPECT_EQ(Rows("SELECT age + 1 FROM users WHERE id = 4"), (V{"NULL"}));
}


TEST_F(SqlTest, JoinsAndAmbiguity) {
    Users();
    Ok("CREATE TABLE orders (id INTEGER NOT NULL, user_id INTEGER, amount INTEGER)");
    Ok("INSERT INTO orders VALUES (10, 1, 100), (11, 1, 50), (12, 3, 70), (13, 9, 5), (14, NULL, 1)");
    EXPECT_EQ(Rows("SELECT u.name, o.amount FROM users u JOIN orders o ON u.id = o.user_id ORDER BY o.amount"),
              (V{"'ann'|50", "'cy'|70", "'ann'|100"}));
    EXPECT_EQ(Rows("SELECT o.id FROM orders o INNER JOIN users u ON o.user_id = u.id WHERE u.city = 'pune' AND o.amount > 60 ORDER BY o.id"),
              (V{"10", "12"}));
    EXPECT_EQ(Rows("SELECT COUNT(*) FROM users JOIN orders ON users.id = orders.user_id"), (V{"3"}));
    EXPECT_EQ(Err("SELECT id FROM users u JOIN orders o ON u.id = o.user_id"),
              "column 'id' is ambiguous (u.id, o.id) at line 1, column 8");
    EXPECT_EQ(Err("SELECT * FROM users u JOIN orders u ON u.id = u.id"), "table name 'u' is used twice: give one an alias");
    EXPECT_EQ(Err("SELECT x.id FROM users u"), "unknown table or alias 'x' at line 1, column 8");
    // With an index on the inner join column, the planner may use it: same result.
    Ok("CREATE INDEX orders_user ON orders (user_id)");
    EXPECT_EQ(Rows("SELECT u.name, o.amount FROM users u JOIN orders o ON u.id = o.user_id ORDER BY o.amount"),
              (V{"'ann'|50", "'cy'|70", "'ann'|100"}));
}


TEST_F(SqlTest, InsertUpdateDelete) {
    Users();
    Ok("INSERT INTO users (name, id) VALUES ('ed', 6)");   // column list; others NULL
    EXPECT_EQ(Rows("SELECT id, name, city, age FROM users WHERE id = 6"), (V{"6|'ed'|NULL|NULL"}));
    QueryResult u = Ok("UPDATE users SET age = age + 1, name = 'x' WHERE city = 'pune' AND age IS NOT NULL");
    EXPECT_EQ(u.message, "UPDATE 2");
    EXPECT_EQ(Rows("SELECT id, name, age FROM users WHERE city = 'pune' ORDER BY id"),
              (V{"1|'x'|32", "3|'x'|41", "4|NULL|NULL"}));
    EXPECT_EQ(Ok("DELETE FROM users WHERE age < 30").message, "DELETE 2");
    EXPECT_EQ(Rows("SELECT id FROM users ORDER BY id"), (V{"1", "3", "4", "6"}));
    EXPECT_EQ(Ok("DELETE FROM users").message, "DELETE 4");
    EXPECT_EQ(Rows("SELECT COUNT(*) FROM users"), (V{"0"}));
    EXPECT_EQ(tabletest::CheckTableConsistency(*db_, db_->Catalog()->GetTable("users")), "");
}


// UPDATE that moves every row forward in the index it scans: each row must
// be updated exactly once (the Halloween problem).
TEST_F(SqlTest, UpdateTouchesEachRowOnce) {
    Ok("CREATE TABLE t (id INTEGER NOT NULL, v INTEGER)");
    Ok("CREATE UNIQUE INDEX t_id ON t (id)");
    for (int i = 0; i < 300; ++i) Ok("INSERT INTO t VALUES (" + std::to_string(i) + ", 0)");
    Ok("ANALYZE t");
    EXPECT_EQ(Ok("UPDATE t SET id = id + 1000, v = v + 1 WHERE id >= 0").message, "UPDATE 300");
    EXPECT_EQ(Rows("SELECT COUNT(*) FROM t WHERE v = 1 AND id >= 1000"), (V{"300"}));
    EXPECT_EQ(tabletest::CheckTableConsistency(*db_, db_->Catalog()->GetTable("t")), "");
}


TEST_F(SqlTest, ErrorsAreClearAndChangeNothing) {
    Users();
    EXPECT_EQ(Err("INSERT INTO users VALUES (1, 'dup', 'x', 1)"), "duplicate key in unique index 'users_id': (id) = (1)");
    EXPECT_EQ(Err("INSERT INTO users VALUES (NULL, 'x', 'y', 1)"), "column 'id' is NOT NULL");
    EXPECT_EQ(Err("INSERT INTO users VALUES (9, 'x')"), "INSERT has 4 target columns but 2 values");
    EXPECT_EQ(Err("INSERT INTO users VALUES (9, 'this name is far too long', 'x', 1)"),
              "value for 'name' is longer than 20 bytes");
    EXPECT_EQ(Err("SELECT * FROM users WHERE name = 5"), "cannot compare VARCHAR name with INTEGER 5 at line 1, column 27");
    EXPECT_EQ(Err("SELECT * FROM users WHERE age + 1"), "WHERE needs a condition, found age + 1 at line 1, column 27");
    EXPECT_EQ(Err("SELECT name + 1 FROM users"), "arithmetic needs INTEGER values, found name at line 1, column 8");
    EXPECT_EQ(Err("SELECT id / 0 FROM users"), "division by zero");
    EXPECT_EQ(Err("SELECT age * 9223372036854775807 FROM users WHERE id = 1"), "integer overflow in age * 9223372036854775807");
    EXPECT_EQ(Err("SELECT * FROM nope"), "no table 'nope'");
    EXPECT_EQ(Err("UPDATE users SET nope = 1"), "table 'users' has no column 'nope'");
    EXPECT_EQ(Err("UPDATE users SET age = 'old'"), "column 'age' is INTEGER, got 'old'");
    QueryResult syntax = s_->Execute("SELECT * FROM users WHERE");
    EXPECT_EQ(syntax.error_line, 1);
    EXPECT_EQ(syntax.error_column, 26);
    // A failing multi-row UPDATE changes nothing (autocommit rolls it back).
    EXPECT_EQ(Err("UPDATE users SET id = 1 WHERE city = 'pune'"), "duplicate key in unique index 'users_id': (id) = (1)");
    EXPECT_EQ(Rows("SELECT id FROM users ORDER BY id"), (V{"1", "2", "3", "4", "5"}));
}


TEST_F(SqlTest, TransactionsCommitRollbackAndFailure) {
    Users();
    Ok("BEGIN");
    Ok("DELETE FROM users WHERE id = 1");
    Ok("INSERT INTO users VALUES (7, 'g', 'goa', 22)");
    EXPECT_EQ(Rows("SELECT COUNT(*) FROM users"), (V{"5"}));
    Ok("ROLLBACK");
    EXPECT_EQ(Rows("SELECT id FROM users ORDER BY id"), (V{"1", "2", "3", "4", "5"}));

    Ok("BEGIN ISOLATION LEVEL READ COMMITTED");
    Ok("UPDATE users SET age = 99 WHERE id = 2");
    Ok("COMMIT");
    EXPECT_EQ(Rows("SELECT age FROM users WHERE id = 2"), (V{"99"}));

    // An error inside a transaction rolls ALL of it back.
    Ok("BEGIN");
    Ok("DELETE FROM users WHERE id = 3");
    EXPECT_EQ(Err("INSERT INTO users VALUES (1, 'dup', 'x', 1)"),
              "duplicate key in unique index 'users_id': (id) = (1); the transaction was rolled back");
    EXPECT_FALSE(s_->InTransaction());
    EXPECT_EQ(Rows("SELECT COUNT(*) FROM users WHERE id = 3"), (V{"1"}));

    EXPECT_EQ(Err("COMMIT"), "no transaction in progress");
    Ok("BEGIN");
    EXPECT_EQ(Err("BEGIN"), "a transaction is already in progress");
    EXPECT_EQ(Err("CREATE TABLE x (a INT)"),
              "CREATE cannot run inside a transaction (it commits on its own): COMMIT or ROLLBACK first");
    Ok("ROLLBACK");

    // Script: stops at the first failure.
    std::vector<QueryResult> rs = s_->ExecuteScript("INSERT INTO users VALUES (8, 'h', 'x', 1); SELECT * FROM nope; INSERT INTO users VALUES (9, 'i', 'x', 1);");
    ASSERT_EQ(rs.size(), 2u);
    EXPECT_EQ(Rows("SELECT COUNT(*) FROM users WHERE id >= 8"), (V{"1"}));
}


// The planner's choices on a table large enough for them to matter, and
// EXPLAIN / EXPLAIN ANALYZE output.
TEST_F(SqlTest, PlannerChoosesIndexesWhenTheyPay) {
    Ok("CREATE TABLE t (id INTEGER NOT NULL, grp INTEGER, v INTEGER)");
    Ok("CREATE UNIQUE INDEX t_id ON t (id)");
    Ok("CREATE INDEX t_grp_v ON t (grp, v)");
    std::string batch;
    for (int i = 0; i < 3000; ++i) {
        batch += (batch.empty() ? "" : ", ") + std::string("(") + std::to_string(i) + ", " + std::to_string(i % 10) +
                 ", " + std::to_string(i) + ")";
        if (i % 500 == 499) {
            Ok("INSERT INTO t VALUES " + batch);
            batch.clear();
        }
    }
    Ok("ANALYZE");
    auto plan = [&](const std::string& q) { return Ok("EXPLAIN " + q).plan; };

    EXPECT_NE(plan("SELECT * FROM t WHERE id = 1234").find("IndexScan t_id"), std::string::npos);
    EXPECT_NE(plan("SELECT * FROM t WHERE id BETWEEN 10 AND 40").find("IndexScan t_id"), std::string::npos);
    EXPECT_NE(plan("SELECT * FROM t WHERE id > 100").find("SeqScan t"), std::string::npos);        // 97% of rows
    EXPECT_NE(plan("SELECT * FROM t WHERE grp = 3 AND v > 2900").find("key: grp = 3 AND v > 2900"), std::string::npos);
    // ORDER BY delivered by the index: no Sort; LIMIT stops the scan early.
    std::string ordered = plan("SELECT id FROM t ORDER BY id LIMIT 5");
    EXPECT_EQ(ordered.find("Sort"), std::string::npos) << ordered;
    EXPECT_NE(ordered.find("stop after 5"), std::string::npos) << ordered;
    EXPECT_NE(plan("SELECT id FROM t WHERE grp = 4 ORDER BY v LIMIT 3").find("IndexScan t_grp_v"), std::string::npos);
    EXPECT_NE(plan("SELECT id FROM t ORDER BY v DESC LIMIT 3").find("Sort by v DESC"), std::string::npos);

    QueryResult a = Ok("EXPLAIN ANALYZE SELECT id FROM t ORDER BY id LIMIT 5");
    EXPECT_NE(a.plan.find("actual rows=5"), std::string::npos) << a.plan;
    EXPECT_EQ(Rows("SELECT id FROM t ORDER BY id LIMIT 3"), (V{"0", "1", "2"}));
}


TEST_F(SqlTest, JoinUsesTheInnerIndexForASelectiveOuter) {
    Ok("CREATE TABLE a (id INTEGER NOT NULL, tag VARCHAR(5))");
    Ok("CREATE TABLE b (id INTEGER NOT NULL, a_id INTEGER)");
    Ok("CREATE INDEX b_a ON b (a_id)");
    std::string ra, rb;
    for (int i = 0; i < 400; ++i) ra += (i ? ", " : "") + std::string("(") + std::to_string(i) + ", 't" + std::to_string(i % 40) + "')";
    for (int i = 0; i < 2000; ++i) rb += (i ? ", " : "") + std::string("(") + std::to_string(i) + ", " + std::to_string(i % 400) + ")";
    Ok("INSERT INTO a VALUES " + ra);
    Ok("INSERT INTO b VALUES " + rb);
    Ok("ANALYZE");
    std::string p = Ok("EXPLAIN SELECT b.id FROM a JOIN b ON a.id = b.a_id WHERE a.tag = 't7'").plan;
    EXPECT_NE(p.find("IndexNestedLoopJoin"), std::string::npos) << p;
    EXPECT_EQ(Rows("SELECT COUNT(*) FROM a JOIN b ON a.id = b.a_id WHERE a.tag = 't7'"), (V{"50"}));
    // Both orders give the same rows.
    EXPECT_EQ(Rows("SELECT COUNT(*) FROM b JOIN a ON b.a_id = a.id WHERE a.tag = 't7'"), (V{"50"}));
}


TEST_F(SqlTest, StatisticsAreRefreshedWhenTheTableGrows) {
    Ok("CREATE TABLE t (id INTEGER NOT NULL)");
    Ok("INSERT INTO t VALUES (1)");
    Ok("SELECT * FROM t");   // first use: analyzed
    std::int64_t before = db_->Stats()->NumAnalyzes();
    std::string rows;
    for (int i = 0; i < 500; ++i) rows += (i ? ", " : "") + std::string("(") + std::to_string(i + 2) + ")";
    Ok("INSERT INTO t VALUES " + rows);
    Ok("SELECT * FROM t WHERE id = 3");
    EXPECT_EQ(db_->Stats()->NumAnalyzes(), before + 1);
    EXPECT_EQ(db_->Stats()->Get(db_->Catalog()->GetTable("t")).rows, 501);
}


// Lost updates prevented through SQL: four sessions move money between
// accounts with UPDATE ... SET balance = balance - x in transactions
// (retrying deadlock victims); the total never changes.
TEST_F(SqlTest, ConcurrentTransfersKeepTheTotal) {
    Ok("CREATE TABLE acct (id INTEGER NOT NULL, balance INTEGER NOT NULL)");
    Ok("CREATE UNIQUE INDEX acct_id ON acct (id)");
    std::string rows;
    for (int i = 0; i < 10; ++i) rows += (i ? ", " : "") + std::string("(") + std::to_string(i) + ", 1000)";
    Ok("INSERT INTO acct VALUES " + rows);
    std::atomic<int> committed{0}, retries{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            Session s(db_.get());
            std::mt19937 r(static_cast<unsigned>(t));
            for (int n = 0; n < 40; ++n) {
                int from = static_cast<int>(r() % 10), to = static_cast<int>(r() % 10);
                if (from == to) continue;
                std::string x = std::to_string(r() % 50);
                while (true) {
                    std::vector<QueryResult> res = s.ExecuteScript(
                        "BEGIN; UPDATE acct SET balance = balance - " + x + " WHERE id = " + std::to_string(from) +
                        "; UPDATE acct SET balance = balance + " + x + " WHERE id = " + std::to_string(to) + "; COMMIT;");
                    if (res.back().ok && res.size() == 4) {
                        ++committed;
                        break;
                    }
                    ++retries;   // deadlock victim: the transaction was rolled back; try again
                }
            }
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(Rows("SELECT COUNT(*) FROM acct"), (V{"10"}));
    QueryResult all = Ok("SELECT balance FROM acct");
    std::int64_t sum = 0;
    for (const Row& row : all.rows) sum += row[0].integer;
    EXPECT_EQ(sum, 10000);
    EXPECT_GT(committed.load(), 0);
    std::printf("    [sql transfers] %d committed, %d retried after deadlocks\n", committed.load(), retries.load());
}

}  // namespace
}  // namespace sql
}  // namespace minidb
