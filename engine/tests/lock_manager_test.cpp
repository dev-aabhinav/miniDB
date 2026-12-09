// Lock manager unit tests (M4). Threads block on locks, so each test checks
// "is it really blocked?" with LockManager::NumWaiting(), never with sleeps
// alone: waiting until a condition holds is deterministic, sleeping is not.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "minidb/lock_manager.h"

namespace minidb {
namespace {

using namespace std::chrono_literals;

const ResourceId kA = ResourceId::Key(1, 100);
const ResourceId kB = ResourceId::Key(1, 200);
const ResourceId kTree = ResourceId::Tree(1);

// Polls until pred() is true (fails the test after 5 s).
template <typename Pred>
void WaitUntil(Pred pred) {
    auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!pred()) {
        ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "condition never became true";
        std::this_thread::sleep_for(1ms);
    }
}


TEST(LockTypesTest, CompatibilityMatrix) {
    using M = LockMode;
    EXPECT_TRUE(LocksCompatible(M::kShared, M::kShared));
    EXPECT_FALSE(LocksCompatible(M::kShared, M::kExclusive));
    EXPECT_FALSE(LocksCompatible(M::kExclusive, M::kExclusive));
    EXPECT_TRUE(LocksCompatible(M::kIntentionExclusive, M::kIntentionExclusive));   // two writers in one tree
    EXPECT_FALSE(LocksCompatible(M::kShared, M::kIntentionExclusive));              // scan vs writer
    EXPECT_TRUE(LocksCompatible(M::kShared, M::kIntentionShared));                  // scan vs reader
    EXPECT_FALSE(LocksCompatible(M::kExclusive, M::kIntentionShared));

    EXPECT_TRUE(LockCovers(M::kExclusive, M::kShared));
    EXPECT_FALSE(LockCovers(M::kShared, M::kExclusive));
    EXPECT_EQ(LockJoin(M::kShared, M::kIntentionExclusive), M::kExclusive);   // no SIX: use X
    EXPECT_EQ(LockJoin(M::kIntentionShared, M::kShared), M::kShared);
}


TEST(LockManagerTest, SharedLocksAreGrantedTogether) {
    LockManager lm(0ms);
    Transaction t1(1), t2(2);
    lm.Lock(&t1, kA, LockMode::kShared);
    lm.Lock(&t2, kA, LockMode::kShared);   // would hang here if S blocked S
    EXPECT_EQ(lm.NumWaiting(), 0);
    lm.ReleaseAll(&t1);
    lm.ReleaseAll(&t2);
}


TEST(LockManagerTest, ExclusiveWaitsForSharedHolder) {
    LockManager lm(0ms);
    Transaction t1(1), t2(2);
    lm.Lock(&t1, kA, LockMode::kShared);

    std::atomic<bool> granted{false};
    std::thread writer([&] {
        lm.Lock(&t2, kA, LockMode::kExclusive);
        granted = true;
    });
    WaitUntil([&] { return lm.NumWaiting() == 1; });
    EXPECT_FALSE(granted.load());

    lm.ReleaseAll(&t1);   // strict 2PL: released at the end of t1
    writer.join();
    EXPECT_TRUE(granted.load());
    EXPECT_EQ(t2.locks.at(kA), LockMode::kExclusive);
    lm.ReleaseAll(&t2);
}


TEST(LockManagerTest, AlreadyHeldStrongerModeReturnsImmediately) {
    LockManager lm(0ms);
    Transaction t1(1);
    lm.Lock(&t1, kA, LockMode::kExclusive);
    lm.Lock(&t1, kA, LockMode::kShared);   // covered by X
    EXPECT_EQ(t1.locks.at(kA), LockMode::kExclusive);
    lm.ReleaseAll(&t1);
    EXPECT_TRUE(t1.locks.empty());
}


// FIFO: a reader that arrives after a waiting writer must wait behind it,
// otherwise a stream of readers could starve the writer forever.
TEST(LockManagerTest, LaterReaderDoesNotOvertakeWaitingWriter) {
    LockManager lm(0ms);
    Transaction reader1(1), writer(2), reader2(3);
    lm.Lock(&reader1, kA, LockMode::kShared);

    std::atomic<int> order{0};
    int writer_pos = 0, reader2_pos = 0;
    std::thread w([&] { lm.Lock(&writer, kA, LockMode::kExclusive); writer_pos = ++order; lm.ReleaseAll(&writer); });
    WaitUntil([&] { return lm.NumWaiting() == 1; });
    std::thread r([&] { lm.Lock(&reader2, kA, LockMode::kShared); reader2_pos = ++order; lm.ReleaseAll(&reader2); });
    WaitUntil([&] { return lm.NumWaiting() == 2; });   // reader2 waits although S is compatible with S

    lm.ReleaseAll(&reader1);
    w.join();
    r.join();
    EXPECT_EQ(writer_pos, 1);
    EXPECT_EQ(reader2_pos, 2);
}


TEST(LockManagerTest, UpgradeWaitsForOtherReaders) {
    LockManager lm(0ms);
    Transaction t1(1), t2(2);
    lm.Lock(&t1, kA, LockMode::kShared);
    lm.Lock(&t2, kA, LockMode::kShared);

    std::atomic<bool> upgraded{false};
    std::thread up([&] {
        lm.Lock(&t1, kA, LockMode::kExclusive);   // read-then-write
        upgraded = true;
    });
    WaitUntil([&] { return lm.NumWaiting() == 1; });
    EXPECT_FALSE(upgraded.load());
    lm.ReleaseAll(&t2);
    up.join();
    EXPECT_EQ(t1.locks.at(kA), LockMode::kExclusive);
    lm.ReleaseAll(&t1);
}


// The classic deadlock: t1 holds A and wants B, t2 holds B and wants A.
// The detector must abort exactly one (the younger, t2) and let t1 finish.
TEST(LockManagerTest, DeadlockAbortsTheYoungestTransaction) {
    LockManager lm(0ms);   // detection run by hand: deterministic
    Transaction t1(1), t2(2);
    lm.Lock(&t1, kA, LockMode::kExclusive);
    lm.Lock(&t2, kB, LockMode::kExclusive);

    std::atomic<bool> t1_done{false}, t2_aborted{false};
    std::thread a([&] { lm.Lock(&t1, kB, LockMode::kExclusive); t1_done = true; });
    std::thread b([&] {
        try {
            lm.Lock(&t2, kA, LockMode::kExclusive);
        } catch (const TransactionAbortedError& e) {
            EXPECT_EQ(e.txn_id, 2u);
            t2_aborted = true;
            lm.ReleaseAll(&t2);   // what Abort does at its end
        }
    });
    WaitUntil([&] { return lm.NumWaiting() == 2; });

    EXPECT_EQ(lm.RunDeadlockDetection(), 1);
    b.join();
    a.join();
    EXPECT_TRUE(t2_aborted.load());
    EXPECT_TRUE(t1_done.load());
    EXPECT_EQ(lm.NumDeadlocks(), 1u);
    lm.ReleaseAll(&t1);
}


// Two readers of the same key both try to upgrade: each waits for the other's
// S lock. A deadlock that involves only one resource.
TEST(LockManagerTest, UpgradeDeadlockIsDetected) {
    LockManager lm(0ms);
    Transaction t1(1), t2(2);
    lm.Lock(&t1, kA, LockMode::kShared);
    lm.Lock(&t2, kA, LockMode::kShared);

    std::atomic<int> aborted{0}, upgraded{0};
    auto upgrade = [&](Transaction* t) {
        try {
            lm.Lock(t, kA, LockMode::kExclusive);
            ++upgraded;
            lm.ReleaseAll(t);
        } catch (const TransactionAbortedError&) {
            ++aborted;
            lm.ReleaseAll(t);
        }
    };
    std::thread a(upgrade, &t1);
    std::thread b(upgrade, &t2);
    WaitUntil([&] { return lm.NumWaiting() == 2; });
    EXPECT_EQ(lm.RunDeadlockDetection(), 1);
    a.join();
    b.join();
    EXPECT_EQ(aborted.load(), 1);
    EXPECT_EQ(upgraded.load(), 1);
    EXPECT_TRUE(t2.deadlock_victim.load());   // the younger one
}


// A three-way cycle t1 -> t2 -> t3 -> t1, found by the background detector.
TEST(LockManagerTest, BackgroundDetectorBreaksThreeWayCycle) {
    LockManager lm(10ms);
    Transaction t1(1), t2(2), t3(3);
    const ResourceId kC = ResourceId::Key(1, 300);
    lm.Lock(&t1, kA, LockMode::kExclusive);
    lm.Lock(&t2, kB, LockMode::kExclusive);
    lm.Lock(&t3, kC, LockMode::kExclusive);

    std::atomic<int> finished{0}, aborted{0};
    auto run = [&](Transaction* t, const ResourceId& want) {
        try {
            lm.Lock(t, want, LockMode::kExclusive);
            ++finished;
        } catch (const TransactionAbortedError&) {
            ++aborted;
        }
        lm.ReleaseAll(t);
    };
    std::thread a(run, &t1, kB), b(run, &t2, kC), c(run, &t3, kA);
    a.join();
    b.join();
    c.join();
    EXPECT_EQ(aborted.load(), 1);   // one victim is enough to break one cycle
    EXPECT_EQ(finished.load(), 2);
    EXPECT_TRUE(t3.deadlock_victim.load());
}


TEST(LockManagerTest, IntentionLocksLetWritersShareATreeButBlockScans) {
    LockManager lm(0ms);
    Transaction w1(1), w2(2), scan(3);
    lm.Lock(&w1, kTree, LockMode::kIntentionExclusive);
    lm.Lock(&w2, kTree, LockMode::kIntentionExclusive);   // two writers, different keys: fine
    lm.Lock(&w1, kA, LockMode::kExclusive);
    lm.Lock(&w2, kB, LockMode::kExclusive);

    std::atomic<bool> scanning{false};
    std::thread s([&] { lm.Lock(&scan, kTree, LockMode::kShared); scanning = true; });
    WaitUntil([&] { return lm.NumWaiting() == 1; });
    EXPECT_FALSE(scanning.load());   // the scan waits for both writers
    lm.ReleaseAll(&w1);
    std::this_thread::sleep_for(20ms);
    EXPECT_FALSE(scanning.load());   // still w2
    lm.ReleaseAll(&w2);
    s.join();
    EXPECT_TRUE(scanning.load());
    lm.ReleaseAll(&scan);
}


TEST(LockManagerTest, VictimFailsFastOnLaterRequests) {
    LockManager lm(0ms);
    Transaction t(7);
    t.deadlock_victim = true;
    EXPECT_THROW(lm.Lock(&t, kA, LockMode::kShared), TransactionAbortedError);
}

}  // namespace
}  // namespace minidb
