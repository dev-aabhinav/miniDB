// Isolation tests (M4), through the full stack: Database + TransactionalTree
// + LockManager + B+ tree + WAL. Each anomaly is first SHOWN at a weak
// isolation level, then shown PREVENTED at a stronger one, so these tests
// double as a definition of what each level means.

#include <gtest/gtest.h>

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "crash_workload.h"
#include "minidb/database.h"
#include "minidb/transactional_tree.h"

namespace minidb {
namespace {

using namespace std::chrono_literals;

template <typename Pred>
void WaitUntil(Pred pred) {
    auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!pred()) {
        ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "condition never became true";
        std::this_thread::sleep_for(1ms);
    }
}

class IsolationTest : public ::testing::Test {
protected:
    void SetUp() override {
        prefix_ = "isolation_test_" + std::to_string(::getpid()) + "_" +
                  ::testing::UnitTest::GetInstance()->current_test_info()->name();
        crashtest::RemoveDatabaseFiles(prefix_);
        DatabaseOptions o;
        o.pool_frames = 256;
        o.fsync = false;   // speed; durability is the crash tests' job
        o.deadlock_detection_interval = 5ms;
        db_ = std::make_unique<Database>(prefix_, o);
        Transaction* txn = db_->Begin();
        tree_ = std::make_unique<BPlusTree>(db_->Bpm(), kInvalidPageId, 8, 8, txn);
        db_->Commit(txn);
        tt_ = std::make_unique<TransactionalTree>(tree_.get(), db_->Locks());
    }
    void TearDown() override {
        tt_.reset();
        tree_.reset();
        db_.reset();
        crashtest::RemoveDatabaseFiles(prefix_);
    }

    void Seed(std::int64_t key, std::int64_t value) {
        Transaction* t = db_->Begin();
        tt_->Insert(t, key, value);
        db_->Commit(t);
    }

    std::string prefix_;
    std::unique_ptr<Database> db_;
    std::unique_ptr<BPlusTree> tree_;
    std::unique_ptr<TransactionalTree> tt_;
};


// ---------- Dirty read: reading data another transaction has not committed ----------

TEST_F(IsolationTest, DirtyReadHappensUnderReadUncommitted) {
    Transaction* writer = db_->Begin();
    tt_->Insert(writer, 5, 500);                 // not committed

    Transaction* reader = db_->Begin(IsolationLevel::kReadUncommitted);
    EXPECT_EQ(tt_->Get(reader, 5), 500);         // sees it: a DIRTY read

    db_->Abort(writer);                          // ... and it never existed
    EXPECT_EQ(tt_->Get(reader, 5), std::nullopt);
    db_->Commit(reader);
}

TEST_F(IsolationTest, DirtyReadPreventedUnderReadCommitted) {
    Transaction* writer = db_->Begin();
    tt_->Insert(writer, 5, 500);                 // holds X on key 5

    Transaction* reader = db_->Begin(IsolationLevel::kReadCommitted);
    std::optional<std::int64_t> seen = 42;
    std::atomic<bool> done{false};
    std::thread r([&] { seen = tt_->Get(reader, 5); done = true; });

    WaitUntil([&] { return db_->Locks()->NumWaiting() == 1; });
    EXPECT_FALSE(done.load());                   // blocked: cannot read uncommitted data

    db_->Abort(writer);                          // releases X after undoing the insert
    r.join();
    EXPECT_EQ(seen, std::nullopt);               // sees the committed state: nothing
    db_->Commit(reader);
}


// ---------- Non-repeatable read: the same read twice gives two answers ----------

TEST_F(IsolationTest, NonRepeatableReadHappensUnderReadCommitted) {
    Seed(7, 70);
    Transaction* t1 = db_->Begin(IsolationLevel::kReadCommitted);
    EXPECT_EQ(tt_->Get(t1, 7), 70);              // S lock released right after

    Transaction* t2 = db_->Begin();
    tt_->Put(t2, 7, 71);                         // not blocked
    db_->Commit(t2);

    EXPECT_EQ(tt_->Get(t1, 7), 71);              // a different answer within one transaction
    db_->Commit(t1);
}

TEST_F(IsolationTest, RepeatableReadUnderSerializable) {
    Seed(7, 70);
    Transaction* t1 = db_->Begin(IsolationLevel::kSerializable);
    EXPECT_EQ(tt_->Get(t1, 7), 70);              // S lock kept until commit

    Transaction* t2 = db_->Begin();
    std::atomic<bool> written{false};
    std::thread w([&] { tt_->Put(t2, 7, 71); db_->Commit(t2); written = true; });
    WaitUntil([&] { return db_->Locks()->NumWaiting() == 1; });

    EXPECT_EQ(tt_->Get(t1, 7), 70);              // same answer
    EXPECT_FALSE(written.load());
    db_->Commit(t1);
    w.join();
    EXPECT_TRUE(written.load());
}


// ---------- Phantom: a new row appears in a range read twice ----------

TEST_F(IsolationTest, PhantomPreventedUnderSerializableScan) {
    for (int k = 0; k < 100; k += 10) Seed(k, k);
    Transaction* t1 = db_->Begin();
    EXPECT_EQ(tt_->Scan(t1, 0, 100).size(), 10u);   // S on the whole tree

    Transaction* t2 = db_->Begin();
    std::atomic<bool> inserted{false};
    std::thread w([&] { tt_->Insert(t2, 55, 55); db_->Commit(t2); inserted = true; });
    WaitUntil([&] { return db_->Locks()->NumWaiting() == 1; });   // IX conflicts with S

    EXPECT_EQ(tt_->Scan(t1, 0, 100).size(), 10u);   // no phantom
    db_->Commit(t1);
    w.join();
    Transaction* t3 = db_->Begin();
    EXPECT_EQ(tt_->Scan(t3, 0, 100).size(), 11u);
    db_->Commit(t3);
}

TEST_F(IsolationTest, PhantomHappensUnderReadCommittedScan) {
    for (int k = 0; k < 100; k += 10) Seed(k, k);
    Transaction* t1 = db_->Begin(IsolationLevel::kReadCommitted);
    EXPECT_EQ(tt_->Scan(t1, 0, 100).size(), 10u);
    Transaction* t2 = db_->Begin();
    tt_->Insert(t2, 55, 55);
    db_->Commit(t2);
    EXPECT_EQ(tt_->Scan(t1, 0, 100).size(), 11u);   // a phantom appeared
    db_->Commit(t1);
}


// ---------- Point phantom: a key that did not exist is locked too ----------

TEST_F(IsolationTest, ReadOfMissingKeyBlocksItsInsertUnderSerializable) {
    Transaction* t1 = db_->Begin();
    EXPECT_EQ(tt_->Get(t1, 99), std::nullopt);       // S on key VALUE 99

    Transaction* t2 = db_->Begin();
    std::atomic<bool> inserted{false};
    std::thread w([&] { tt_->Insert(t2, 99, 1); db_->Commit(t2); inserted = true; });
    WaitUntil([&] { return db_->Locks()->NumWaiting() == 1; });
    EXPECT_EQ(tt_->Get(t1, 99), std::nullopt);
    db_->Commit(t1);
    w.join();
}


// ---------- Lost update and deadlocks under load ----------

// Read-modify-write increments from 4 threads. Two transactions that both read
// the counter and then try to write it deadlock on the S -> X upgrade; the
// detector aborts one, which retries. No increment may be lost.
TEST_F(IsolationTest, ConcurrentIncrementsLoseNoUpdates) {
    Seed(1, 0);
    constexpr int kThreads = 4;
    constexpr int kIncrements = 50;
    std::atomic<int> retries{0};

    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < kIncrements; ++i) {
                while (true) {
                    Transaction* txn = db_->Begin();
                    try {
                        std::int64_t v = *tt_->Get(txn, 1);
                        tt_->Put(txn, 1, v + 1);
                        db_->Commit(txn);
                        break;
                    } catch (const TransactionAbortedError&) {
                        db_->Abort(txn);
                        ++retries;
                    }
                }
            }
        });
    }
    for (auto& th : threads) th.join();

    Transaction* check = db_->Begin();
    EXPECT_EQ(tt_->Get(check, 1), kThreads * kIncrements);
    db_->Commit(check);
    // Whether deadlocks occur here depends on how the threads happen to
    // overlap (a run where they barely overlapped had none), so it is only
    // reported, never asserted. ReadThenWriteBySameKeyDeadlocks below forces one.
    std::printf("    [measured] %d increments, %d deadlock retries\n", kThreads * kIncrements, retries.load());
}


// The deadlock behind lost-update prevention, forced deterministically: two
// transactions both read key 1 (S locks), then both write it. Each upgrade
// waits for the other's S lock: a cycle. Exactly one must be aborted (the
// younger), and the other's write must go through.
TEST_F(IsolationTest, ReadThenWriteBySameKeyDeadlocks) {
    Seed(1, 10);
    Transaction* older = db_->Begin();
    Transaction* younger = db_->Begin();
    ASSERT_EQ(tt_->Get(older, 1), 10);
    ASSERT_EQ(tt_->Get(younger, 1), 10);

    std::atomic<bool> older_wrote{false}, younger_aborted{false};
    std::thread a([&] { tt_->Put(older, 1, 11); older_wrote = true; });
    std::thread b([&] {
        try {
            tt_->Put(younger, 1, 12);
        } catch (const TransactionAbortedError&) {
            younger_aborted = true;
        }
    });
    b.join();                 // the detector (every 5 ms) aborts the younger one
    EXPECT_TRUE(younger_aborted.load());
    db_->Abort(younger);      // releases its S lock: now the older one can upgrade
    a.join();
    EXPECT_TRUE(older_wrote.load());
    db_->Commit(older);

    Transaction* check = db_->Begin();
    EXPECT_EQ(tt_->Get(check, 1), 11);
    db_->Commit(check);
    EXPECT_GE(db_->Locks()->NumDeadlocks(), 1u);
}


// Bank transfers between 20 accounts from 4 threads, while an auditor thread
// sums all balances with serializable scans. Money is never created or lost:
// every audit and the final state must show the same total.
TEST_F(IsolationTest, BankTransfersKeepTheTotalUnderSerializable) {
    constexpr int kAccounts = 20;
    constexpr std::int64_t kStart = 1000;
    for (int a = 0; a < kAccounts; ++a) Seed(a, kStart);
    const std::int64_t total = kAccounts * kStart;

    std::atomic<bool> stop{false};
    std::atomic<int> audits{0}, aborts{0};

    auto auditor = [&] {
        do {   // at least one audit, whatever the thread timing
            Transaction* t = db_->Begin();
            try {
                std::int64_t sum = 0;
                for (const auto& [k, v] : tt_->Scan(t, 0, kAccounts)) sum += v;
                db_->Commit(t);
                ASSERT_EQ(sum, total);
                ++audits;
            } catch (const TransactionAbortedError&) {
                db_->Abort(t);
            }
        } while (!stop.load());
    };

    auto teller = [&](int seed) {
        std::mt19937 rng(seed);
        std::uniform_int_distribution<int> acct(0, kAccounts - 1);
        std::uniform_int_distribution<int> amount(1, 50);
        for (int i = 0; i < 150; ++i) {
            int from = acct(rng), to = acct(rng);
            if (from == to) continue;
            int x = amount(rng);
            while (true) {
                Transaction* t = db_->Begin();
                try {
                    std::int64_t a = *tt_->Get(t, from);
                    std::int64_t b = *tt_->Get(t, to);
                    if (a >= x) {
                        tt_->Put(t, from, a - x);
                        tt_->Put(t, to, b + x);
                    }
                    if (rng() % 10 == 0) {
                        db_->Abort(t);   // some transfers are cancelled: must leave no trace
                    } else {
                        db_->Commit(t);
                    }
                    break;
                } catch (const TransactionAbortedError&) {
                    db_->Abort(t);
                    ++aborts;
                }
            }
        }
    };

    std::thread aud(auditor);
    std::vector<std::thread> tellers;
    for (int t = 0; t < 4; ++t) tellers.emplace_back(teller, 100 + t);
    for (auto& th : tellers) th.join();
    stop = true;
    aud.join();

    Transaction* t = db_->Begin();
    std::int64_t sum = 0;
    for (const auto& [k, v] : tt_->Scan(t, 0, kAccounts)) {
        sum += v;
        EXPECT_GE(v, 0) << "account " << k;
    }
    db_->Commit(t);
    EXPECT_EQ(sum, total);
    EXPECT_GT(audits.load(), 0);
    EXPECT_EQ(tree_->CheckIntegrity(), "");
    std::printf("    [measured] %d audits, %d deadlock aborts, %llu deadlocks detected\n", audits.load(),
                aborts.load(), static_cast<unsigned long long>(db_->Locks()->NumDeadlocks()));
}

}  // namespace
}  // namespace minidb
