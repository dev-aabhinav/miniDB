// Randomized crash testing: a child process runs a stream of transactions
// (inserts, removes, commits, aborts, checkpoints) and is killed with SIGKILL
// at a random moment, over and over, on the SAME database files. A kill can
// land anywhere: mid-operation, mid-commit, mid-rollback, mid-checkpoint, or
// during the recovery the next child runs when it opens the database.
//
// After every kill the database is recovered (on a copy) and must contain
// exactly the committed transactions, with a valid B+ tree. The loop itself
// is in crash_workload.h, shared with tools/crash_test.cpp for long runs.
//
// Power-loss mode additionally throws away a random part of the log that was
// never fsynced, which is what a power cut can do (often mid-record: a torn tail). That catches a commit that
// returns before its COMMIT record is durable, or a page written before its
// log records (a WAL-rule violation).

#include <gtest/gtest.h>

#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/mman.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <chrono>
#include <vector>
#include <atomic>
#include <thread>
#include <random>
#include <fstream>

#include "crash_workload.h"
#include "minidb/table_manager.h"
#include "minidb/transactional_tree.h"
#include "table_test_util.h"

namespace minidb {
namespace {

using namespace crashtest;

// Sanitizer builds run 5-15x slower, so a child needs longer than the normal
// kill window just to open the database and start its threads. Without a
// wider window the test would kill every child before any transaction
// finished, and the "made progress" check below would (rightly) fail.
int KillWindowUs() {
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
    return 25000 * 8;
#else
    return 25000;
#endif
}

std::string Prefix(const char* name) {
    return std::string("crash_test_") + std::to_string(::getpid()) + "_" + name;
}

// Any failure is also appended to crash_test_failures.log in the working
// directory, so the evidence survives even when the test runner's own output
// is lost (a rare failure seen once in a full parallel run had no output).
void LogFailure(const char* label, const CrashLoopOptions& opt, const CrashLoopResult& r) {
    if (r.error.empty() && r.transactions > 0) return;
    if (FILE* f = std::fopen("crash_test_failures.log", "a")) {
        std::fprintf(f, "%s: seed %llu threads %d power_loss %d window %d us: kills %d, transactions %llu, error: %s\n",
                     label, static_cast<unsigned long long>(opt.seed), opt.threads, opt.power_loss ? 1 : 0,
                     opt.max_delay_us, r.kills, static_cast<unsigned long long>(r.transactions),
                     r.error.empty() ? "(none)" : r.error.c_str());
        std::fclose(f);
    }
}

void Report(const char* label, const CrashLoopResult& r) {
    std::printf("    [%s] %d kills, %llu transactions decided, %llu recoveries with losers, "
                "%llu killed mid-operation, %llu torn tails\n",
                label, r.kills, static_cast<unsigned long long>(r.transactions),
                static_cast<unsigned long long>(r.recoveries_with_losers),
                static_cast<unsigned long long>(r.recoveries_with_physical_undo),
                static_cast<unsigned long long>(r.recoveries_with_torn_tail));
}

TEST(CrashRecoveryTest, RandomKillsPreserveCommittedDataAndTreeInvariants) {
    CrashLoopOptions opt;
    opt.max_delay_us = KillWindowUs();
    opt.iterations = 30;
    opt.seed = 2026;
    CrashLoopResult r = RunCrashLoop(Prefix("kill"), opt);
    LogFailure("kill", opt, r);
    EXPECT_EQ(r.error, "");
    EXPECT_EQ(r.kills, 30);
    EXPECT_GT(r.transactions, 0u);   // the workload made progress across crashes
    Report("crash test", r);
}

TEST(CrashRecoveryTest, RandomKillsWithSimulatedPowerLoss) {
    CrashLoopOptions opt;
    opt.max_delay_us = KillWindowUs();
    opt.iterations = 30;
    opt.seed = 7;
    opt.power_loss = true;
    CrashLoopResult r = RunCrashLoop(Prefix("power"), opt);
    LogFailure("power", opt, r);
    EXPECT_EQ(r.error, "");
    EXPECT_EQ(r.kills, 30);
    EXPECT_GT(r.transactions, 0u);
    Report("crash test, power loss", r);
}

// Four workload threads share one tree (and its pages, splits and merges) but
// not keys. A kill leaves several operations half-done at once. Physical undo
// of each is only correct because an operation keeps every page it changed
// write-latched until its OP_END is logged (ADR 0017), so no two unfinished
// operations can have touched the same page.
TEST(CrashRecoveryTest, RandomKillsWithFourConcurrentThreads) {
    CrashLoopOptions opt;
    opt.max_delay_us = KillWindowUs();
    opt.iterations = 25;
    opt.seed = 99;
    opt.threads = 4;
    opt.child_pool_frames = 64;   // 4 threads may each hold several pins at once
    CrashLoopResult r = RunCrashLoop(Prefix("threads"), opt);
    LogFailure("threads", opt, r);
    EXPECT_EQ(r.error, "");
    EXPECT_EQ(r.kills, 25);
    EXPECT_GT(r.transactions, 0u);
    Report("crash test, 4 threads", r);
}

TEST(CrashRecoveryTest, RandomKillsWithFourThreadsAndPowerLoss) {
    CrashLoopOptions opt;
    opt.max_delay_us = KillWindowUs();
    opt.iterations = 25;
    opt.seed = 123;
    opt.threads = 4;
    opt.child_pool_frames = 64;
    opt.power_loss = true;
    CrashLoopResult r = RunCrashLoop(Prefix("threads_power"), opt);
    LogFailure("threads_power", opt, r);
    EXPECT_EQ(r.error, "");
    EXPECT_EQ(r.kills, 25);
    EXPECT_GT(r.transactions, 0u);
    Report("crash test, 4 threads, power loss", r);
}


// ---------------------------------------------------------------
// Bank transfers with locks + kill -9 (M4): atomicity, isolation and
// recovery together. Money moves between 20 accounts in locked transactions
// from 4 threads (with deadlock retries and some cancelled transfers). After
// every crash and recovery the total must be exactly what it was at the
// start, and no balance negative. A transfer applied halfway (one Put without
// the other), a lost committed transfer, or a rollback that clobbered another
// transfer would all break the total.
// ---------------------------------------------------------------

struct BankShared {
    std::atomic<std::uint64_t> committed;
    std::atomic<std::uint64_t> durable_end;
};

std::int64_t SumAccounts(TransactionalTree& tt, Database& db, int accounts) {
    Transaction* t = db.Begin();
    std::int64_t sum = 0;
    for (const auto& [k, v] : tt.Scan(t, 0, accounts)) {
        if (v < 0) sum = -1'000'000'000;   // poison: negative balance
        sum += v;
    }
    db.Commit(t);
    return sum;
}

void RunBankCrashLoop(const std::string& prefix, int iterations, bool power_loss, std::uint64_t seed) {
    constexpr int kAccounts = 20;
    constexpr std::int64_t kStart = 1000;
    const std::int64_t total = kAccounts * kStart;
    RemoveDatabaseFiles(prefix);
    const std::string verify = prefix + "_verify";

    page_id_t header;
    {
        Database db(prefix);
        Transaction* t = db.Begin();
        BPlusTree tree(db.Bpm(), kInvalidPageId, 6, 6, t);
        header = tree.HeaderPageId();
        TransactionalTree tt(&tree, db.Locks());
        for (int a = 0; a < kAccounts; ++a) tt.Insert(t, a, kStart);
        db.Commit(t);
    }

    auto* shared = static_cast<BankShared*>(::mmap(nullptr, sizeof(BankShared), PROT_READ | PROT_WRITE,
                                                   MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    new (shared) BankShared{};
    {
        std::ifstream wal(prefix + ".wal", std::ios::binary | std::ios::ate);
        shared->durable_end.store(static_cast<std::uint64_t>(wal.tellg()));
    }
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<int> delay_us(0, KillWindowUs());

    for (int it = 0; it < iterations; ++it) {
        std::uint64_t committed_before = shared->committed.load();
        std::fflush(nullptr);
        pid_t pid = ::fork();
        if (pid == 0) {
            DatabaseOptions o;
            o.pool_frames = 64;
            o.deadlock_detection_interval = std::chrono::milliseconds(5);
            o.durable_observer = [shared](lsn_t end) { shared->durable_end.store(end); };
            Database db(prefix, o);
            BPlusTree tree(db.Bpm(), header);
            TransactionalTree tt(&tree, db.Locks());
            auto teller = [&](std::uint64_t s) {
                std::mt19937 r(static_cast<unsigned>(s));
                std::uniform_int_distribution<int> acct(0, kAccounts - 1), amount(1, 50);
                while (true) {
                    int from = acct(r), to = acct(r);
                    if (from == to) continue;
                    int x = amount(r);
                    Transaction* t = db.Begin();
                    try {
                        std::int64_t a = *tt.Get(t, from);
                        std::int64_t b = *tt.Get(t, to);
                        if (a >= x) {
                            tt.Put(t, from, a - x);
                            tt.Put(t, to, b + x);
                        }
                        if (r() % 8 == 0) {
                            db.Abort(t);
                        } else {
                            db.Commit(t);
                            ++shared->committed;
                        }
                    } catch (const TransactionAbortedError&) {
                        db.Abort(t);
                    }
                }
            };
            std::vector<std::thread> threads;
            for (int t = 1; t < 4; ++t) threads.emplace_back(teller, seed * 10 + it * 4 + t);
            teller(seed * 10 + it * 4);
            std::abort();
        }

        // Half the iterations: let some transfers commit first (see ensure_progress).
        if (it % 2 == 1) {
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (shared->committed.load() == committed_before && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        }
        std::this_thread::sleep_for(std::chrono::microseconds(delay_us(rng)));
        ::kill(pid, SIGKILL);
        int status = 0;
        ::waitpid(pid, &status, 0);
        ASSERT_TRUE(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL)
            << "iteration " << it << ": child died some other way (status " << status << ")";

        if (power_loss) {
            std::uint64_t durable = shared->durable_end.load();
            std::ifstream wal(prefix + ".wal", std::ios::binary | std::ios::ate);
            std::uint64_t size = static_cast<std::uint64_t>(wal.tellg());
            wal.close();
            std::uint64_t cut = size > durable ? std::uniform_int_distribution<std::uint64_t>(durable, size)(rng) : durable;
            ASSERT_EQ(::truncate((prefix + ".wal").c_str(), static_cast<off_t>(cut)), 0);
            shared->durable_end.store(cut);   // what survived a power failure is on disk (see crash_workload.h)
        }

        CopyDatabaseFiles(prefix, verify);
        {
            Database db(verify);
            BPlusTree tree(db.Bpm(), header);
            TransactionalTree tt(&tree, db.Locks());
            ASSERT_EQ(tree.CheckIntegrity(), "") << "iteration " << it;
            ASSERT_EQ(SumAccounts(tt, db, kAccounts), total) << "iteration " << it;
        }
        RemoveDatabaseFiles(verify);
    }
    EXPECT_GT(shared->committed.load(), 0u);
    std::printf("    [bank crash test%s] %d kills, %llu transfers committed, total preserved every time\n",
                power_loss ? ", power loss" : "", iterations,
                static_cast<unsigned long long>(shared->committed.load()));
    ::munmap(shared, sizeof(BankShared));
    RemoveDatabaseFiles(prefix);
}

// MINIDB_BANK_KILLS overrides the number of kills for long runs, e.g.
//   MINIDB_BANK_KILLS=300 ./build/unit_tests --gtest_filter='*BankTransfersWithLocks*'
int BankKills() {
    const char* env = std::getenv("MINIDB_BANK_KILLS");
    return env != nullptr ? std::atoi(env) : 20;
}

TEST(CrashRecoveryTest, BankTransfersWithLocksSurviveKills) {
    RunBankCrashLoop(Prefix("bank"), BankKills(), false, 3);
}

TEST(CrashRecoveryTest, BankTransfersWithLocksSurviveKillsAndPowerLoss) {
    RunBankCrashLoop(Prefix("bank_power"), BankKills(), true, 4);
}


// ---------------------------------------------------------------
// Tables with indexes + kill -9 (M5).
//
// "Orders" move money between each other: a transaction deletes two rows and
// inserts two new rows (new ids) whose amounts add up to the same total.
// Four threads, READ COMMITTED reads through an index, deadlock retries,
// some rollbacks, some attempts to insert a duplicate id (UNIQUE index).
// After every kill and recovery:
//   - the number of rows and the sum of amounts are exactly as at the start
//     (a half-applied transaction would break one of them);
//   - the heap and both indexes agree entry for entry (CheckTableConsistency);
//   - ids are unique (the UNIQUE index would otherwise be inconsistent).
// ---------------------------------------------------------------

struct TableShared {
    std::atomic<std::uint64_t> committed;
    std::atomic<std::uint64_t> durable_end;
};

Schema OrdersSchema() {
    return Schema({Column::Integer("id", false), Column::Varchar("customer", 12, false), Column::Integer("amount", false)});
}

void RunTableCrashLoop(const std::string& prefix, int iterations, bool power_loss, std::uint64_t seed) {
    constexpr int kRows = 40;
    constexpr int kCustomers = 5;
    constexpr std::int64_t kAmount = 100;
    RemoveDatabaseFiles(prefix);
    const std::string verify = prefix + "_verify";
    {
        Database db(prefix);
        TableInfo* t = db.Catalog()->CreateTable("orders", OrdersSchema());
        db.Catalog()->CreateIndex("orders_id", "orders", {"id"}, true);
        db.Catalog()->CreateIndex("orders_customer", "orders", {"customer", "amount"}, false);
        TableManager tm(db.Catalog(), db.Locks());
        Transaction* txn = db.Begin();
        for (int i = 0; i < kRows; ++i) {
            tm.Insert(txn, t, {Value::Integer(i), Value::Varchar("c" + std::to_string(i % kCustomers)),
                               Value::Integer(kAmount)});
        }
        db.Commit(txn);
    }

    auto* shared = static_cast<TableShared*>(::mmap(nullptr, sizeof(TableShared), PROT_READ | PROT_WRITE,
                                                    MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    new (shared) TableShared{};
    {
        std::ifstream wal(prefix + ".wal", std::ios::binary | std::ios::ate);
        shared->durable_end.store(static_cast<std::uint64_t>(wal.tellg()));
    }
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<int> delay_us(0, KillWindowUs());

    for (int it = 0; it < iterations; ++it) {
        std::uint64_t committed_before = shared->committed.load();
        std::fflush(nullptr);
        pid_t pid = ::fork();
        if (pid == 0) {
            DatabaseOptions o;
            o.pool_frames = 64;
            o.deadlock_detection_interval = std::chrono::milliseconds(5);
            o.durable_observer = [shared](lsn_t end) { shared->durable_end.store(end); };
            Database db(prefix, o);
            TableInfo* t = db.Catalog()->GetTable("orders");
            IndexInfo* by_customer = db.Catalog()->GetIndex("orders_customer");
            TableManager tm(db.Catalog(), db.Locks());
            auto worker = [&](int thread) {
                std::mt19937_64 r(seed * 1000 + static_cast<std::uint64_t>(it) * 8 + static_cast<std::uint64_t>(thread));
                // New ids: unique across threads and iterations (killed
                // children never reuse a prefix).
                std::int64_t next_id = (static_cast<std::int64_t>(it) * 8 + thread + 1) * 1'000'000'000LL;
                while (true) {
                    Transaction* txn = db.Begin(IsolationLevel::kReadCommitted);
                    try {
                        // Two rows, found through the index (no lock kept on
                        // them: READ COMMITTED). Each must still be the same
                        // row when deleted under its X lock (see Delete).
                        std::vector<std::pair<RID, Row>> picked;
                        for (int k = 0; k < 2; ++k) {
                            Value c = Value::Varchar("c" + std::to_string(r() % kCustomers));
                            auto rows = tm.IndexScan(txn, by_customer, {c}, {c});
                            if (!rows.empty()) picked.push_back(rows[r() % rows.size()]);
                        }
                        bool ok = picked.size() == 2 && picked[0].first != picked[1].first;
                        for (std::size_t k = 0; ok && k < 2; ++k) {
                            std::optional<Row> gone = tm.Delete(txn, t, picked[k].first);
                            ok = gone.has_value() && (*gone)[0] == picked[k].second[0];
                        }
                        if (!ok) {
                            db.Abort(txn);   // someone got there first: try again
                            continue;
                        }
                        std::int64_t a = picked[0].second[2].integer;
                        std::int64_t b = picked[1].second[2].integer;
                        std::int64_t x = static_cast<std::int64_t>(r() % 30);
                        if (x > a) x = a;
                        tm.Insert(txn, t, {Value::Integer(next_id++), Value::Varchar("c" + std::to_string(r() % kCustomers)),
                                           Value::Integer(a - x)});
                        std::int64_t last = next_id++;
                        tm.Insert(txn, t, {Value::Integer(last), Value::Varchar("c" + std::to_string(r() % kCustomers)),
                                           Value::Integer(b + x)});
                        if (r() % 10 == 0) {
                            // A duplicate id must be refused (and then the
                            // whole transaction is rolled back).
                            tm.Insert(txn, t, {Value::Integer(last), Value::Varchar("dup"), Value::Integer(0)});
                            std::abort();   // not reached if the UNIQUE index works
                        }
                        if (r() % 8 == 0) {
                            db.Abort(txn);
                        } else {
                            db.Commit(txn);
                            ++shared->committed;
                        }
                    } catch (const TransactionAbortedError&) {
                        db.Abort(txn);
                    } catch (const DuplicateKeyError&) {
                        db.Abort(txn);
                    }
                }
            };
            std::vector<std::thread> threads;
            for (int k = 1; k < 4; ++k) threads.emplace_back(worker, k);
            worker(0);
            std::abort();
        }

        if (it % 2 == 1) {   // half the iterations: let something commit first
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (shared->committed.load() == committed_before && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        }
        std::this_thread::sleep_for(std::chrono::microseconds(delay_us(rng)));
        ::kill(pid, SIGKILL);
        int status = 0;
        ::waitpid(pid, &status, 0);
        ASSERT_TRUE(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL)
            << "iteration " << it << ": child died some other way (status " << status
            << "; SIGABRT = a duplicate id was accepted or an exception escaped)";

        if (power_loss) {
            std::uint64_t durable = shared->durable_end.load();
            std::ifstream wal(prefix + ".wal", std::ios::binary | std::ios::ate);
            std::uint64_t size = static_cast<std::uint64_t>(wal.tellg());
            wal.close();
            std::uint64_t cut = size > durable ? std::uniform_int_distribution<std::uint64_t>(durable, size)(rng) : durable;
            ASSERT_EQ(::truncate((prefix + ".wal").c_str(), static_cast<off_t>(cut)), 0);
            shared->durable_end.store(cut);   // what survived a power failure is on disk (see crash_workload.h)
        }

        CopyDatabaseFiles(prefix, verify);
        {
            Database db(verify);
            TableInfo* t = db.Catalog()->GetTable("orders");
            ASSERT_NE(t, nullptr);
            ASSERT_EQ(tabletest::CheckTableConsistency(db, t), "") << "iteration " << it;
            auto rows = t->heap->ScanAll();
            std::int64_t sum = 0;
            for (const auto& [rid, bytes] : rows) sum += DecodeRow(t->schema, bytes)[2].integer;
            ASSERT_EQ(rows.size(), static_cast<std::size_t>(kRows)) << "iteration " << it;
            ASSERT_EQ(sum, kRows * kAmount) << "iteration " << it;
        }
        RemoveDatabaseFiles(verify);
    }
    EXPECT_GT(shared->committed.load(), 0u);
    std::printf("    [table crash test%s] %d kills, %llu transactions committed, rows, sum and indexes consistent every time\n",
                power_loss ? ", power loss" : "", iterations,
                static_cast<unsigned long long>(shared->committed.load()));
    ::munmap(shared, sizeof(TableShared));
    RemoveDatabaseFiles(prefix);
}

// MINIDB_TABLE_KILLS overrides the number of kills for long runs.
int TableKills() {
    const char* env = std::getenv("MINIDB_TABLE_KILLS");
    return env != nullptr ? std::atoi(env) : 20;
}

TEST(CrashRecoveryTest, TablesWithIndexesSurviveKills) {
    RunTableCrashLoop(Prefix("table"), TableKills(), false, 5);
}

TEST(CrashRecoveryTest, TablesWithIndexesSurviveKillsAndPowerLoss) {
    RunTableCrashLoop(Prefix("table_power"), TableKills(), true, 6);
}

}  // namespace
}  // namespace minidb
