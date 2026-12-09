// Catalog, secondary indexes and transactional table access (M5).

#include <gtest/gtest.h>

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <random>
#include <thread>

#include "crash_workload.h"
#include "minidb/catalog.h"
#include "minidb/database.h"
#include "minidb/table_manager.h"
#include "table_test_util.h"

namespace minidb {
namespace {

using crashtest::RemoveDatabaseFiles;
using crashtest::RunInChildAndCrash;
using tabletest::CheckTableConsistency;
using tabletest::RowSet;

class CatalogTest : public ::testing::Test {
protected:
    void SetUp() override {
        prefix_ = "catalog_test_" + std::to_string(::getpid()) + "_" +
                  ::testing::UnitTest::GetInstance()->current_test_info()->name();
        RemoveDatabaseFiles(prefix_);
    }
    void TearDown() override { RemoveDatabaseFiles(prefix_); }

    static DatabaseOptions Options() {
        DatabaseOptions o;
        o.pool_frames = 64;
        o.deadlock_detection_interval = std::chrono::milliseconds(5);
        return o;
    }

    static Schema Users() {
        return Schema({Column::Integer("id", false), Column::Varchar("email", 24), Column::Varchar("city", 10),
                       Column::Integer("age")});
    }
    static Row User(std::int64_t id, const std::string& email, const std::string& city, std::int64_t age) {
        return {Value::Integer(id), email.empty() ? Value::Null() : Value::Varchar(email), Value::Varchar(city),
                Value::Integer(age)};
    }

    std::string prefix_;
};


TEST_F(CatalogTest, NewDatabaseHasAnEmptyCatalogOnPageZero) {
    Database db(prefix_, Options());
    EXPECT_TRUE(db.Catalog()->Tables().empty());
    EXPECT_EQ(db.Catalog()->GetTable("users"), nullptr);
}


// Tables, indexes and rows survive a clean close and reopen: the catalog is
// read back from its system tables.
TEST_F(CatalogTest, TablesIndexesAndRowsSurviveReopen) {
    {
        Database db(prefix_, Options());
        TableInfo* t = db.Catalog()->CreateTable("users", Users());
        db.Catalog()->CreateIndex("users_email", "users", {"email"}, /*unique=*/true);
        db.Catalog()->CreateIndex("users_city_age", "users", {"city", "age"}, false);
        TableManager tm(db.Catalog(), db.Locks());
        Transaction* txn = db.Begin();
        tm.Insert(txn, t, User(1, "ann@x.org", "pune", 31));
        tm.Insert(txn, t, User(2, "bo@x.org", "delhi", 25));
        tm.Insert(txn, t, User(3, "", "pune", 40));
        db.Commit(txn);
    }
    Database db(prefix_, Options());
    Catalog* c = db.Catalog();
    ASSERT_EQ(c->Tables().size(), 1u);
    TableInfo* t = c->GetTable("users");
    ASSERT_NE(t, nullptr);
    EXPECT_EQ(t->schema, Users());
    ASSERT_EQ(c->IndexesOf(t).size(), 2u);
    IndexInfo* by_city = c->GetIndex("users_city_age");
    ASSERT_NE(by_city, nullptr);
    EXPECT_EQ(by_city->ColumnList(), "city, age");
    EXPECT_TRUE(c->GetIndex("users_email")->unique);
    EXPECT_EQ(CheckTableConsistency(db, t), "");

    TableManager tm(db.Catalog(), db.Locks());
    Transaction* txn = db.Begin();
    auto pune = tm.IndexScan(txn, by_city, {Value::Varchar("pune")}, {Value::Varchar("pune")});
    ASSERT_EQ(pune.size(), 2u);
    EXPECT_EQ(pune[0].second[0], Value::Integer(1));   // index order: age 31 before 40
    EXPECT_EQ(pune[1].second[0], Value::Integer(3));
    db.Commit(txn);
}


TEST_F(CatalogTest, InvalidDdlIsRejected) {
    Database db(prefix_, Options());
    Catalog* c = db.Catalog();
    c->CreateTable("users", Users());
    EXPECT_THROW(c->CreateTable("users", Users()), std::invalid_argument);       // exists
    EXPECT_THROW(c->CreateTable("Users", Users()), std::invalid_argument);       // not lowercase
    EXPECT_THROW(c->CreateTable("mdb_tables", Users()), std::invalid_argument);  // reserved
    std::vector<Column> wide;
    for (int i = 0; i < 21; ++i) wide.push_back(Column::Varchar("c" + std::to_string(i), 200));
    EXPECT_THROW(c->CreateTable("wide", Schema(wide)), std::invalid_argument);   // rows up to ~4.3 KB
    EXPECT_THROW(c->CreateIndex("i", "nope", {"id"}, false), std::invalid_argument);
    EXPECT_THROW(c->CreateIndex("i", "users", {"nope"}, false), std::invalid_argument);
    c->CreateIndex("i", "users", {"id"}, false);
    EXPECT_THROW(c->CreateIndex("i", "users", {"age"}, false), std::invalid_argument);   // name in use
}


// A UNIQUE index cannot be built over duplicates; the failed DDL leaves no
// trace, not even after a reopen.
TEST_F(CatalogTest, UniqueIndexOverDuplicatesFailsCleanly) {
    {
        Database db(prefix_, Options());
        TableInfo* t = db.Catalog()->CreateTable("users", Users());
        TableManager tm(db.Catalog(), db.Locks());
        Transaction* txn = db.Begin();
        tm.Insert(txn, t, User(1, "same@x.org", "pune", 1));
        tm.Insert(txn, t, User(2, "same@x.org", "pune", 2));
        db.Commit(txn);
        EXPECT_THROW(db.Catalog()->CreateIndex("u", "users", {"email"}, true), DuplicateKeyError);
        EXPECT_EQ(db.Catalog()->GetIndex("u"), nullptr);
        EXPECT_NO_THROW(db.Catalog()->CreateIndex("u", "users", {"city"}, false));   // the name is free again
    }
    Database db(prefix_, Options());
    ASSERT_EQ(db.Catalog()->IndexesOf(db.Catalog()->GetTable("users")).size(), 1u);
    EXPECT_FALSE(db.Catalog()->GetIndex("u")->unique);
}


// Random inserts and deletes (some in transactions that abort) on a table
// with three indexes; after each transaction the heap and every index must
// agree exactly, and IndexScan must return what a filtered full scan does.
TEST_F(CatalogTest, IndexesStayInStepWithTheHeap) {
    Database db(prefix_, Options());
    TableInfo* t = db.Catalog()->CreateTable("users", Users());
    db.Catalog()->CreateIndex("by_id", "users", {"id"}, true);
    IndexInfo* by_city = db.Catalog()->CreateIndex("by_city_age", "users", {"city", "age"}, false);
    db.Catalog()->CreateIndex("by_email", "users", {"email"}, false);
    TableManager tm(db.Catalog(), db.Locks());

    std::mt19937_64 rng(5);
    const char* cities[] = {"", "delhi", "pune", "pune2", "zz"};
    std::int64_t next_id = 0;
    for (int round = 0; round < 60; ++round) {
        Transaction* txn = db.Begin();
        auto rows = tm.Scan(txn, t);
        for (int op = 0; op < 20; ++op) {
            if (rows.empty() || rng() % 3 != 0) {
                std::string email = rng() % 4 == 0 ? "" : "u" + std::to_string(rng() % 30) + "@x";
                std::int64_t age = static_cast<std::int64_t>(rng() % 7) - 3;
                tm.Insert(txn, t, User(next_id++, email, cities[rng() % 5], age));
            } else {
                std::size_t i = rng() % rows.size();
                std::optional<Row> gone = tm.Delete(txn, t, rows[i].first);
                ASSERT_TRUE(gone.has_value());
                EXPECT_EQ(*gone, rows[i].second);
                rows.erase(rows.begin() + static_cast<long>(i));
            }
        }
        if (round % 4 == 3) db.Abort(txn); else db.Commit(txn);
        ASSERT_EQ(CheckTableConsistency(db, t), "") << "round " << round;
    }

    Transaction* txn = db.Begin();
    auto all = tm.Scan(txn, t);
    for (const char* city : cities) {
        std::size_t expected = 0;
        for (const auto& [rid, row] : all) {
            if (row[2] == Value::Varchar(city) && row[3].integer >= -1 && row[3].integer <= 2) ++expected;
        }
        auto got = tm.IndexScan(txn, by_city, {Value::Varchar(city), Value::Integer(-1)},
                                {Value::Varchar(city), Value::Integer(2)});
        EXPECT_EQ(got.size(), expected) << city;
        for (std::size_t i = 1; i < got.size(); ++i) {
            EXPECT_LE(got[i - 1].second[3].integer, got[i].second[3].integer);   // index order
        }
    }
    db.Commit(txn);
}


TEST_F(CatalogTest, UniqueIndexRejectsDuplicatesButAllowsManyNulls) {
    Database db(prefix_, Options());
    TableInfo* t = db.Catalog()->CreateTable("users", Users());
    db.Catalog()->CreateIndex("by_email", "users", {"email"}, true);
    TableManager tm(db.Catalog(), db.Locks());

    Transaction* txn = db.Begin();
    tm.Insert(txn, t, User(1, "a@x", "pune", 1));
    try {
        tm.Insert(txn, t, User(2, "a@x", "delhi", 2));
        FAIL() << "duplicate accepted";
    } catch (const DuplicateKeyError& e) {
        EXPECT_EQ(std::string(e.what()), "duplicate key in unique index 'by_email': (email) = ('a@x')");
    }
    tm.Insert(txn, t, User(3, "", "pune", 3));   // NULL
    tm.Insert(txn, t, User(4, "", "pune", 4));   // another NULL: fine
    db.Commit(txn);

    EXPECT_EQ(CheckTableConsistency(db, t), "");
    EXPECT_EQ(RowSet(t).size(), 3u);   // the failed insert left nothing behind
}


// The holder of a unique key may still roll back: a second inserter WAITS
// for it, then succeeds (holder aborted) or fails (holder committed).
TEST_F(CatalogTest, UniqueConflictWaitsForTheRunningHolder) {
    Database db(prefix_, Options());
    TableInfo* t = db.Catalog()->CreateTable("users", Users());
    db.Catalog()->CreateIndex("by_email", "users", {"email"}, true);
    TableManager tm(db.Catalog(), db.Locks());

    for (bool holder_commits : {false, true}) {
        std::string email = holder_commits ? "second@x" : "first@x";
        Transaction* holder = db.Begin();
        tm.Insert(holder, t, User(1, email, "pune", 1));

        std::atomic<int> outcome{0};   // 0 running, 1 inserted, 2 duplicate
        std::thread other([&] {
            Transaction* txn = db.Begin();
            try {
                tm.Insert(txn, t, User(2, email, "delhi", 2));
                db.Commit(txn);
                outcome = 1;
            } catch (const DuplicateKeyError&) {
                db.Abort(txn);
                outcome = 2;
            }
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        EXPECT_EQ(outcome.load(), 0) << "must wait while the holder runs";
        if (holder_commits) db.Commit(holder); else db.Abort(holder);
        other.join();
        EXPECT_EQ(outcome.load(), holder_commits ? 2 : 1);
        EXPECT_EQ(CheckTableConsistency(db, t), "");
    }
}


// Isolation with table locks: READ UNCOMMITTED sees an uncommitted row,
// READ COMMITTED waits for the writer instead (no dirty read).
TEST_F(CatalogTest, DirtyReadOnlyUnderReadUncommitted) {
    Database db(prefix_, Options());
    TableInfo* t = db.Catalog()->CreateTable("users", Users());
    TableManager tm(db.Catalog(), db.Locks());

    Transaction* writer = db.Begin();
    tm.Insert(writer, t, User(1, "w@x", "pune", 1));

    Transaction* ru = db.Begin(IsolationLevel::kReadUncommitted);
    EXPECT_EQ(tm.Scan(ru, t).size(), 1u);   // sees the uncommitted row
    db.Commit(ru);

    std::atomic<int> seen{-1};
    std::thread reader([&] {
        Transaction* rc = db.Begin(IsolationLevel::kReadCommitted);
        seen = static_cast<int>(tm.Scan(rc, t).size());
        db.Commit(rc);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_EQ(seen.load(), -1) << "READ COMMITTED must wait for the writer";
    db.Abort(writer);
    reader.join();
    EXPECT_EQ(seen.load(), 0);   // the row never existed for it
}


// SERIALIZABLE: an index scan blocks an insert into the scanned table until
// the reader commits, so reading the same range twice gives the same rows.
TEST_F(CatalogTest, SerializableIndexScanHasNoPhantoms) {
    Database db(prefix_, Options());
    TableInfo* t = db.Catalog()->CreateTable("users", Users());
    IndexInfo* by_city = db.Catalog()->CreateIndex("by_city", "users", {"city"}, false);
    TableManager tm(db.Catalog(), db.Locks());
    Transaction* setup = db.Begin();
    tm.Insert(setup, t, User(1, "a@x", "pune", 1));
    db.Commit(setup);

    Transaction* reader = db.Begin(IsolationLevel::kSerializable);
    auto first = tm.IndexScan(reader, by_city, {Value::Varchar("pune")}, {Value::Varchar("pune")});
    std::atomic<bool> inserted{false};
    std::thread writer([&] {
        Transaction* w = db.Begin();
        tm.Insert(w, t, User(2, "b@x", "pune", 2));
        db.Commit(w);
        inserted = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    auto second = tm.IndexScan(reader, by_city, {Value::Varchar("pune")}, {Value::Varchar("pune")});
    EXPECT_EQ(first.size(), second.size());
    EXPECT_FALSE(inserted.load());
    db.Commit(reader);
    writer.join();
    EXPECT_TRUE(inserted.load());
}


// CREATE INDEX while other threads keep inserting: the build waits for the
// running writers, and every writer after it maintains the new index.
TEST_F(CatalogTest, CreateIndexWhileWritersRun) {
    Database db(prefix_, Options());
    TableInfo* t = db.Catalog()->CreateTable("users", Users());
    TableManager tm(db.Catalog(), db.Locks());
    std::atomic<bool> stop{false};
    std::atomic<std::int64_t> next_id{0};
    std::atomic<int> commits{0};
    std::vector<std::thread> writers;
    for (int w = 0; w < 3; ++w) {
        writers.emplace_back([&] {
            while (!stop) {
                Transaction* txn = db.Begin();
                try {
                    for (int i = 0; i < 5; ++i) {
                        std::int64_t id = next_id++;
                        tm.Insert(txn, t, User(id, "e" + std::to_string(id), "c" + std::to_string(id % 7), id % 50));
                    }
                    db.Commit(txn);
                    ++commits;
                } catch (const TransactionAbortedError&) {
                    db.Abort(txn);
                }
            }
        });
    }
    // Build the indexes over existing rows AND while writers are mid-transaction.
    while (commits.load() < 3) std::this_thread::yield();
    db.Catalog()->CreateIndex("by_city", "users", {"city", "age"}, false);
    db.Catalog()->CreateIndex("by_email", "users", {"email"}, true);
    int after = commits.load();
    while (commits.load() < after + 3) std::this_thread::yield();   // writers that must maintain both indexes
    stop = true;
    for (auto& w : writers) w.join();
    EXPECT_EQ(CheckTableConsistency(db, t), "");
}


// Four threads fight over 16 ids in a UNIQUE index: inserts that conflict
// (waiting for the holder, then failing or retrying), deletes of rows others
// are deleting, deadlocks, rollbacks. Afterwards: rows = committed inserts -
// committed deletes, ids unique, heap and indexes in step.
TEST_F(CatalogTest, ContendedUniqueInsertsAndDeletes) {
    Database db(prefix_, Options());
    TableInfo* t = db.Catalog()->CreateTable("users", Users());
    IndexInfo* by_id = db.Catalog()->CreateIndex("by_id", "users", {"id"}, true);
    db.Catalog()->CreateIndex("by_city", "users", {"city"}, false);
    TableManager tm(db.Catalog(), db.Locks());
    std::atomic<long> inserted{0}, deleted{0}, duplicates{0}, deadlocks{0};

    auto worker = [&](unsigned seed) {
        std::mt19937 r(seed);
        for (int n = 0; n < 150; ++n) {
            Transaction* txn = db.Begin(IsolationLevel::kReadCommitted);
            long ins = 0, del = 0;
            try {
                for (int op = 0; op < 3; ++op) {
                    std::int64_t id = static_cast<std::int64_t>(r() % 16);
                    if (r() % 2 == 0) {
                        tm.Insert(txn, t, User(id, "", "c" + std::to_string(id % 3), 0));
                        ++ins;
                    } else {
                        auto found = tm.IndexScan(txn, by_id, {Value::Integer(id)}, {Value::Integer(id)});
                        if (!found.empty()) {
                            std::optional<Row> gone = tm.Delete(txn, t, found[0].first);
                            if (gone && (*gone)[0] == Value::Integer(id)) {
                                ++del;
                            } else if (gone) {
                                throw DuplicateKeyError("slot reused by another row: roll back");
                            }
                        }
                    }
                }
                if (r() % 5 == 0) {
                    db.Abort(txn);
                } else {
                    db.Commit(txn);
                    inserted += ins;
                    deleted += del;
                }
            } catch (const DuplicateKeyError&) {
                ++duplicates;
                db.Abort(txn);
            } catch (const TransactionAbortedError&) {
                ++deadlocks;
                db.Abort(txn);
            }
        }
    };
    std::vector<std::thread> threads;
    for (unsigned i = 0; i < 4; ++i) threads.emplace_back(worker, 100 + i);
    for (auto& th : threads) th.join();

    EXPECT_EQ(CheckTableConsistency(db, t), "");
    EXPECT_EQ(static_cast<long>(RowSet(t).size()), inserted.load() - deleted.load());
    std::printf("    [contended unique] %ld inserts, %ld deletes committed; %ld duplicate refusals, %ld deadlock victims\n",
                inserted.load(), deleted.load(), duplicates.load(), deadlocks.load());
}


// kill -9 with committed rows and an unfinished transaction that inserted
// and deleted rows (and their index entries): after recovery the table and
// its indexes hold exactly the committed rows and agree with each other.
TEST_F(CatalogTest, CrashRecoveryKeepsHeapAndIndexesInStep) {
    {
        Database db(prefix_, Options());
        db.Catalog()->CreateTable("users", Users());
        db.Catalog()->CreateIndex("by_id", "users", {"id"}, true);
        db.Catalog()->CreateIndex("by_city", "users", {"city", "age"}, false);
    }
    std::multiset<std::string> committed;
    ASSERT_TRUE(RunInChildAndCrash(prefix_, Options(), [&](Database& db) {
        TableInfo* t = db.Catalog()->GetTable("users");
        TableManager tm(db.Catalog(), db.Locks());
        Transaction* txn = db.Begin();
        for (int i = 0; i < 300; ++i) tm.Insert(txn, t, User(i, "e" + std::to_string(i), "c" + std::to_string(i % 9), i % 40));
        db.Commit(txn);
        Transaction* loser = db.Begin();
        auto rows = tm.Scan(loser, t);
        for (std::size_t i = 0; i < rows.size(); i += 3) tm.Delete(loser, t, rows[i].first);
        for (int i = 300; i < 500; ++i) tm.Insert(loser, t, User(i, "e" + std::to_string(i), "x", i));
        db.Log()->FlushAll();
    }));
    for (int i = 0; i < 300; ++i) {
        committed.insert(Value::Integer(i).ToString() + "|'e" + std::to_string(i) + "'|'c" + std::to_string(i % 9) +
                         "'|" + std::to_string(i % 40) + "|");
    }

    Database db(prefix_, Options());
    TableInfo* t = db.Catalog()->GetTable("users");
    ASSERT_NE(t, nullptr);
    EXPECT_EQ(db.LastRecovery().losers, 1u);
    EXPECT_EQ(RowSet(t), committed);
    EXPECT_EQ(CheckTableConsistency(db, t), "");
}

}  // namespace
}  // namespace minidb
