// Multi-threaded stress tests (M3). Run them under ThreadSanitizer too: the
// CI's tsan job does. TSan reports any data race (two threads touching the
// same memory, one writing, without synchronization) even when the result
// happens to come out right.
//
// The trick that makes these tests exact despite concurrency: every writer
// thread owns its own keys (key % kThreads == thread id), so it always knows
// precisely what its keys must look like, even while other threads are
// splitting and merging the very same pages.

#include <gtest/gtest.h>

#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "crash_workload.h"
#include "minidb/b_plus_tree.h"
#include "minidb/database.h"
#include "minidb/extendible_hash_table.h"
#include "minidb/page_guard.h"

namespace minidb {
namespace {

constexpr int kThreads = 4;

class ConcurrencyTest : public ::testing::Test {
protected:
    void SetUp() override {
        path_ = "concurrency_test_" + std::to_string(::getpid()) + "_" +
                ::testing::UnitTest::GetInstance()->current_test_info()->name();
        crashtest::RemoveDatabaseFiles(path_);
    }
    void TearDown() override { crashtest::RemoveDatabaseFiles(path_); }
    std::string path_;
};

std::int64_t V(std::int64_t key) { return key * 10 + 7; }

// Runs fn(thread_id) on kThreads threads and waits for all of them.
template <typename Fn>
void RunThreads(int n, Fn fn) {
    std::vector<std::thread> threads;
    for (int t = 0; t < n; ++t) {
        threads.emplace_back(fn, t);
    }
    for (std::thread& th : threads) {
        th.join();
    }
}


// ---------------------------------------------------------------
// Buffer pool + page latches
// ---------------------------------------------------------------

// 64 pages each hold a counter; 32 frames force constant eviction. Threads
// increment random counters under the page's write latch. If the pool or the
// latch let two threads in at once, increments would be lost.
TEST_F(ConcurrencyTest, BufferPoolCountersUnderWriteLatches) {
    DiskManager dm(path_ + ".db");
    BufferPoolManager bpm(32, &dm);

    constexpr int kPages = 64;
    constexpr int kOpsPerThread = 20000;
    for (int i = 0; i < kPages; ++i) {
        page_id_t pid;
        bpm.NewPage(&pid);
        bpm.UnpinPage(pid, true);
    }

    RunThreads(kThreads, [&](int t) {
        std::mt19937 rng(100 + t);
        std::uniform_int_distribution<int> page(0, kPages - 1);
        for (int i = 0; i < kOpsPerThread; ++i) {
            page_id_t pid = page(rng);
            if (i % 4 == 0) {
                PageGuard g = FetchPageRead(&bpm, pid);   // readers share the latch
                std::int64_t c;
                std::memcpy(&c, g.Data() + 64, sizeof(c));
                ASSERT_GE(c, 0);
            } else {
                PageGuard g = FetchPageWrite(&bpm, pid);
                std::int64_t c;
                std::memcpy(&c, g.Data() + 64, sizeof(c));
                ++c;
                std::memcpy(g.Data() + 64, &c, sizeof(c));
                g.MarkDirty();
            }
        }
    });

    std::int64_t total = 0;
    for (int pid = 0; pid < kPages; ++pid) {
        PageGuard g = FetchPageRead(&bpm, pid);
        std::int64_t c;
        std::memcpy(&c, g.Data() + 64, sizeof(c));
        total += c;
    }
    EXPECT_EQ(total, static_cast<std::int64_t>(kThreads) * kOpsPerThread * 3 / 4);
    EXPECT_GT(bpm.Misses(), 0u);   // pages really were evicted and re-read meanwhile
}


// ---------------------------------------------------------------
// B+ tree
// ---------------------------------------------------------------

// Interleaved keys (thread t inserts every 4th key) make all threads hit the
// SAME leaves, so splits race constantly. Tiny nodes = many levels of splits.
TEST_F(ConcurrencyTest, BPlusTreeConcurrentInsertsInterleavedKeys) {
    DiskManager dm(path_ + ".db");
    BufferPoolManager bpm(256, &dm);
    BPlusTree tree(&bpm, kInvalidPageId, 4, 4);

    constexpr std::int64_t kN = 20000;
    RunThreads(kThreads, [&](int t) {
        for (std::int64_t k = t; k < kN; k += kThreads) {
            ASSERT_TRUE(tree.Insert(k, V(k)));
        }
    });

    EXPECT_EQ(tree.CheckIntegrity(), "");
    std::int64_t expected = 0;
    for (auto it = tree.Begin(); it.Valid(); it.Next()) {
        ASSERT_EQ(it.Key(), expected);
        ASSERT_EQ(it.Value(), V(expected));
        ++expected;
    }
    EXPECT_EQ(expected, kN);
}


// Writers insert and remove random keys of their own (checking their own keys
// with Find as they go), while scanner threads continuously walk the whole
// tree and check that keys come out strictly increasing.
void MixedWorkload(BPlusTree& tree, int ops_per_writer) {
    constexpr int kWriters = kThreads;
    constexpr int kScanners = 2;
    constexpr std::int64_t kKeysPerWriter = 3000;

    std::vector<std::set<std::int64_t>> model(kWriters);
    std::atomic<int> writers_done{0};
    std::atomic<std::int64_t> scans{0};

    RunThreads(kWriters + kScanners, [&](int t) {
        if (t < kWriters) {
            std::mt19937_64 rng(7 + t);
            std::uniform_int_distribution<std::int64_t> slot(0, kKeysPerWriter - 1);
            std::uniform_int_distribution<int> op(0, 9);
            for (int i = 0; i < ops_per_writer; ++i) {
                std::int64_t k = slot(rng) * kWriters + t;   // this writer's keys only
                int o = op(rng);
                if (o < 5) {
                    ASSERT_EQ(tree.Insert(k, V(k)), model[t].insert(k).second) << "insert " << k;
                } else if (o < 8) {
                    ASSERT_EQ(tree.Remove(k), model[t].erase(k) == 1) << "remove " << k;
                } else {
                    std::optional<std::int64_t> found = tree.Find(k);
                    ASSERT_EQ(found.has_value(), model[t].count(k) == 1) << "find " << k;
                    if (found) {
                        ASSERT_EQ(*found, V(k));
                    }
                }
            }
            ++writers_done;
        } else {
            // Scanner: keys must be strictly increasing and carry their values,
            // whatever the writers are doing to the pages underneath.
            // do-while: at least one scan even if the writers finish first
            // (otherwise "scans > 0" below would depend on thread timing).
            do {
                std::int64_t prev = -1;
                for (auto it = tree.Begin(); it.Valid(); it.Next()) {
                    ASSERT_GT(it.Key(), prev);
                    ASSERT_EQ(it.Value(), V(it.Key()));
                    prev = it.Key();
                }
                ++scans;
            } while (writers_done.load() < kWriters);
        }
    });

    EXPECT_GT(scans.load(), 0);
    EXPECT_EQ(tree.CheckIntegrity(), "");

    std::set<std::int64_t> all;
    for (const auto& m : model) all.insert(m.begin(), m.end());
    std::set<std::int64_t> actual;
    for (auto it = tree.Begin(); it.Valid(); it.Next()) actual.insert(it.Key());
    EXPECT_EQ(actual, all);
}

TEST_F(ConcurrencyTest, BPlusTreeMixedWorkloadOptimisticAndScans) {
    DiskManager dm(path_ + ".db");
    BufferPoolManager bpm(512, &dm);
    BPlusTree tree(&bpm, kInvalidPageId, 4, 4);
    MixedWorkload(tree, 12000);
    EXPECT_GT(tree.OptimisticRetries(), 0u);   // the pessimistic path ran too
}

TEST_F(ConcurrencyTest, BPlusTreeMixedWorkloadPessimisticOnly) {
    DiskManager dm(path_ + ".db");
    BufferPoolManager bpm(512, &dm);
    BPlusTree tree(&bpm, kInvalidPageId, 4, 4);
    tree.SetOptimisticWrites(false);
    MixedWorkload(tree, 6000);
}

// Small pool: pages are evicted and re-read while other threads latch them.
TEST_F(ConcurrencyTest, BPlusTreeMixedWorkloadUnderEviction) {
    DiskManager dm(path_ + ".db");
    BufferPoolManager bpm(160, &dm, ReplacementPolicy::kLRU2);
    BPlusTree tree(&bpm, kInvalidPageId, 4, 4);
    MixedWorkload(tree, 6000);
    EXPECT_GT(bpm.Misses(), 0u);
}


// ---------------------------------------------------------------
// Extendible hash table
// ---------------------------------------------------------------

// Bucket size 8: thousands of splits and several directory doublings while
// other threads insert, remove and look up.
TEST_F(ConcurrencyTest, HashTableConcurrentInsertRemoveFind) {
    DiskManager dm(path_ + ".db");
    BufferPoolManager bpm(512, &dm);
    ExtendibleHashTable table(&bpm, kInvalidPageId, 8);

    constexpr std::int64_t kPerThread = 6000;
    RunThreads(kThreads, [&](int t) {
        for (std::int64_t i = 0; i < kPerThread; ++i) {
            std::int64_t k = i * kThreads + t;
            ASSERT_TRUE(table.Insert(k, V(k)));
            if (i % 3 == 0) {
                ASSERT_TRUE(table.Remove(k));
            }
            if (i % 5 == 0) {
                std::int64_t probe = (i / 2) * kThreads + t;   // an earlier key of ours
                std::optional<std::int64_t> found = table.Find(probe);
                ASSERT_EQ(found.has_value(), (i / 2) % 3 != 0) << "key " << probe;
            }
        }
    });

    for (int t = 0; t < kThreads; ++t) {
        for (std::int64_t i = 0; i < kPerThread; ++i) {
            std::int64_t k = i * kThreads + t;
            ASSERT_EQ(table.Find(k).has_value(), i % 3 != 0) << "key " << k;
        }
    }
    EXPECT_EQ(table.Stats().num_keys, kThreads * (kPerThread - kPerThread / 3));
    EXPECT_GT(table.NumDoublings(), 5);
}


// ---------------------------------------------------------------
// Transactions + WAL with several threads
// ---------------------------------------------------------------

// Threads run transactions (commit or abort) on their own keys through one
// Database. Rollbacks run concurrently with other threads' inserts that split
// and merge the same pages: logical undo must still restore exactly.
TEST_F(ConcurrencyTest, ConcurrentTransactionsCommitAndAbort) {
    DatabaseOptions o;
    o.pool_frames = 256;
    o.fsync = false;   // speed: durability is tested by the crash tests
    Database db(path_, o);
    page_id_t header;
    {
        Transaction* txn = db.Begin();
        BPlusTree tree(db.Bpm(), kInvalidPageId, 4, 4, txn);
        header = tree.HeaderPageId();
        db.Commit(txn);
    }
    BPlusTree tree(db.Bpm(), header);

    std::vector<std::set<std::int64_t>> model(kThreads);
    RunThreads(kThreads, [&](int t) {
        std::mt19937_64 rng(31 + t);
        std::uniform_int_distribution<std::int64_t> slot(0, 999);
        std::uniform_int_distribution<int> pct(0, 99);
        for (int txn_no = 0; txn_no < 150; ++txn_no) {
            Transaction* txn = db.Begin();
            std::set<std::int64_t> after = model[t];
            for (int i = 0; i < 10; ++i) {
                std::int64_t k = slot(rng) * kThreads + t;
                if (pct(rng) < 60) {
                    ASSERT_EQ(tree.Insert(k, V(k), txn), after.insert(k).second);
                } else {
                    ASSERT_EQ(tree.Remove(k, txn), after.erase(k) == 1);
                }
            }
            if (pct(rng) < 25) {
                db.Abort(txn);
            } else {
                db.Commit(txn);
                model[t] = std::move(after);
            }
        }
    });

    EXPECT_EQ(tree.CheckIntegrity(), "");
    std::set<std::int64_t> all;
    for (const auto& m : model) all.insert(m.begin(), m.end());
    std::set<std::int64_t> actual;
    for (auto it = tree.Begin(); it.Valid(); it.Next()) actual.insert(it.Key());
    EXPECT_EQ(actual, all);
}

}  // namespace
}  // namespace minidb
