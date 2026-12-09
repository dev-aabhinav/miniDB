// Visitor sessions (M7): namespaces, read-only shared tables, limits,
// statement timeouts, DROP TABLE.

#include <gtest/gtest.h>

#include <unistd.h>

#include "crash_workload.h"
#include "minidb/database.h"
#include "minidb/sql/session.h"
#include "minidb/table_manager.h"

namespace minidb {
namespace sql {
namespace {

class SqlPolicyTest : public ::testing::Test {
protected:
    void SetUp() override {
        prefix_ = "sql_policy_" + std::to_string(::getpid()) + "_" +
                  ::testing::UnitTest::GetInstance()->current_test_info()->name();
        crashtest::RemoveDatabaseFiles(prefix_);
        db_ = std::make_unique<Database>(prefix_);
        admin_ = std::make_unique<Session>(db_.get());
        Admin("CREATE TABLE users (id INTEGER NOT NULL, name VARCHAR(10))");
        Admin("CREATE UNIQUE INDEX users_id ON users (id)");
        std::string rows;
        for (int i = 0; i < 10; ++i) rows += (i ? ", " : "") + std::string("(") + std::to_string(i) + ", 'u')";
        Admin("INSERT INTO users VALUES " + rows);
        a_ = Visitor("v_aaaa0001_");
        b_ = Visitor("v_bbbb0002_");
    }
    void TearDown() override {
        a_.reset();
        b_.reset();
        admin_.reset();
        db_.reset();
        crashtest::RemoveDatabaseFiles(prefix_);
    }
    void Admin(const std::string& sql) { ASSERT_TRUE(admin_->Execute(sql).ok) << sql; }
    std::unique_ptr<Session> Visitor(const std::string& prefix) {
        SessionPolicy p;
        p.table_prefix = prefix;
        p.shared_tables_read_only = true;
        p.max_tables = 2;
        p.max_rows_per_table = 5;
        p.max_result_rows = 3;
        p.statement_timeout = std::chrono::milliseconds(200);
        return std::make_unique<Session>(db_.get(), IsolationLevel::kSerializable, p);
    }
    static std::string Err(Session& s, const std::string& sql) {
        QueryResult r = s.Execute(sql);
        EXPECT_FALSE(r.ok) << sql;
        return r.error;
    }
    static QueryResult Ok(Session& s, const std::string& sql) {
        QueryResult r = s.Execute(sql);
        EXPECT_TRUE(r.ok) << sql << " -> " << r.error;
        return r;
    }

    std::string prefix_;
    std::unique_ptr<Database> db_;
    std::unique_ptr<Session> admin_, a_, b_;
};


TEST_F(SqlPolicyTest, SharedTablesAreReadableButNotWritable) {
    EXPECT_EQ(Ok(*a_, "SELECT COUNT(*) FROM users").rows[0][0].integer, 10);
    const std::string ro = "table 'users' is shared and read-only: CREATE TABLE your own to write";
    EXPECT_EQ(Err(*a_, "INSERT INTO users VALUES (99, 'x')"), ro);
    EXPECT_EQ(Err(*a_, "UPDATE users SET name = 'x'"), ro);
    EXPECT_EQ(Err(*a_, "DELETE FROM users"), ro);
    EXPECT_EQ(Err(*a_, "DROP TABLE users"), ro);
    EXPECT_EQ(Err(*a_, "CREATE INDEX x ON users (name)"), ro);
    EXPECT_EQ(Ok(*admin_, "SELECT COUNT(*) FROM users").rows[0][0].integer, 10);   // unchanged
}


TEST_F(SqlPolicyTest, VisitorsHaveTheirOwnInvisibleTables) {
    Ok(*a_, "CREATE TABLE notes (id INTEGER NOT NULL, body VARCHAR(20))");
    Ok(*a_, "INSERT INTO notes VALUES (1, 'hello'), (2, 'world')");
    Ok(*a_, "CREATE UNIQUE INDEX notes_id ON notes (id)");
    EXPECT_EQ(Ok(*a_, "SELECT body FROM notes WHERE id = 2").rows[0][0], Value::Varchar("world"));
    // B sees nothing of A's, not even through the internal name.
    EXPECT_EQ(Err(*b_, "SELECT * FROM notes"), "no table 'notes'");
    EXPECT_EQ(Err(*b_, "SELECT * FROM v_aaaa0001_notes"), "no table 'v_aaaa0001_notes'");
    // B can have its own "notes".
    Ok(*b_, "CREATE TABLE notes (x INTEGER)");
    EXPECT_EQ(Ok(*b_, "SELECT COUNT(*) FROM notes").rows[0][0].integer, 0);
    // Internal names never show: errors, plans, joins with shared tables.
    EXPECT_EQ(Err(*a_, "INSERT INTO notes VALUES (1, 'dup')"),
              "duplicate key in unique index 'notes_id': (id) = (1)");
    std::string plan = Ok(*a_, "EXPLAIN SELECT n.body FROM notes n JOIN users u ON n.id = u.id").plan;
    EXPECT_EQ(plan.find("v_aaaa"), std::string::npos) << plan;
    EXPECT_EQ(Ok(*a_, "SELECT COUNT(*) FROM notes n JOIN users u ON n.id = u.id").rows[0][0].integer, 2);
    EXPECT_EQ(Err(*a_, "CREATE TABLE v_mine (x INTEGER)"), "names starting with v_ are reserved");
    // The admin (no prefix) sees everything by internal name.
    EXPECT_EQ(Ok(*admin_, "SELECT COUNT(*) FROM v_aaaa0001_notes").rows[0][0].integer, 2);
}


TEST_F(SqlPolicyTest, LimitsAreEnforced) {
    Ok(*a_, "CREATE TABLE t1 (x INTEGER)");
    Ok(*a_, "CREATE TABLE t2 (x INTEGER)");
    EXPECT_EQ(Err(*a_, "CREATE TABLE t3 (x INTEGER)"), "you can have at most 2 tables: DROP TABLE one first");
    Ok(*a_, "INSERT INTO t1 VALUES (1), (2), (3), (4), (5)");
    EXPECT_EQ(Err(*a_, "INSERT INTO t1 VALUES (6)"), "a table can hold at most 5 rows here");
    QueryResult r = Ok(*a_, "SELECT id FROM users ORDER BY id");
    EXPECT_EQ(r.rows.size(), 3u);
    EXPECT_TRUE(r.truncated);
    Ok(*a_, "DROP TABLE t2");
    Ok(*a_, "CREATE TABLE t3 (x INTEGER)");   // room again
    EXPECT_EQ(Err(*a_, "SELECT * FROM t2"), "no table 't2'");
}


TEST_F(SqlPolicyTest, LongStatementsTimeOut) {
    std::string rows;
    for (int i = 0; i < 3000; ++i) rows += (i ? ", " : "") + std::string("(") + std::to_string(i) + ")";
    Admin("CREATE TABLE big (x INTEGER)");
    Admin("INSERT INTO big VALUES " + rows);
    // 9 million pairs, none matching: far more than 200 ms.
    QueryResult r = a_->Execute("SELECT COUNT(*) FROM big b1 JOIN big b2 ON b1.x = b2.x + 100000");
    EXPECT_FALSE(r.ok);
    EXPECT_EQ(r.error, "statement timed out after 200 ms");
    EXPECT_LT(r.elapsed_ms, 2000.0);
    // The session is fine afterwards.
    EXPECT_EQ(Ok(*a_, "SELECT COUNT(*) FROM big").rows[0][0].integer, 3000);
    // Inside a transaction the timeout rolls it back like any error.
    Ok(*a_, "CREATE TABLE mine (x INTEGER)");
    Ok(*a_, "BEGIN");
    Ok(*a_, "INSERT INTO mine VALUES (1)");
    EXPECT_EQ(Err(*a_, "SELECT COUNT(*) FROM big b1 JOIN big b2 ON b1.x = b2.x + 100000"),
              "statement timed out after 200 ms; the transaction was rolled back");
    EXPECT_EQ(Ok(*a_, "SELECT COUNT(*) FROM mine").rows[0][0].integer, 0);
}


// DROP TABLE removes the table for good (also after a reopen); a pointer
// obtained before the drop cannot be used to write into it.
TEST_F(SqlPolicyTest, DropTableIsDurableAndStalePointersAreRefused) {
    Admin("CREATE TABLE gone (x INTEGER)");
    Admin("CREATE INDEX gone_x ON gone (x)");
    Admin("INSERT INTO gone VALUES (1)");
    TableInfo* stale = db_->Catalog()->GetTable("gone");
    Admin("DROP TABLE gone");
    EXPECT_EQ(db_->Catalog()->GetTable("gone"), nullptr);
    EXPECT_EQ(db_->Catalog()->GetIndex("gone_x"), nullptr);
    TableManager tm(db_->Catalog(), db_->Locks());
    Transaction* t = db_->Begin();
    EXPECT_THROW(tm.Insert(t, stale, {Value::Integer(2)}), std::invalid_argument);
    db_->Abort(t);
    Admin("BEGIN");
    EXPECT_EQ(Err(*admin_, "DROP TABLE users"),
              "DROP cannot run inside a transaction (it commits on its own): COMMIT or ROLLBACK first");
    Admin("ROLLBACK");
    a_.reset();
    b_.reset();
    admin_.reset();
    db_.reset();
    db_ = std::make_unique<Database>(prefix_);
    EXPECT_EQ(db_->Catalog()->GetTable("gone"), nullptr);
    EXPECT_NE(db_->Catalog()->GetTable("users"), nullptr);
    Session s(db_.get());
    Ok(s, "CREATE TABLE gone (y VARCHAR(5))");   // the name is free again
}

}  // namespace
}  // namespace sql
}  // namespace minidb
