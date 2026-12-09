// Deterministic crash scenarios. Each test lets a CHILD process do some work
// and then die by SIGKILL at a precise moment (no destructors, no flushing),
// and the parent then opens the database (running recovery) and checks:
//   - committed transactions are all there,
//   - uncommitted ones left no trace,
//   - the B+ tree is structurally valid.

#include <gtest/gtest.h>

#include <unistd.h>

#include <cstdio>
#include <fstream>
#include <map>
#include <string>

#include "crash_workload.h"
#include "minidb/b_plus_tree.h"
#include "minidb/database.h"

namespace minidb {
namespace {

using crashtest::FlushLogAndDie;
using crashtest::ReadAll;
using crashtest::RunInChildAndCrash;

using KV = std::map<std::int64_t, std::int64_t>;

constexpr int kLeafMax = 4;
constexpr int kInternalMax = 4;   // tiny nodes: every few inserts split, every few removes merge

std::int64_t V(std::int64_t key) { return key * 10 + 7; }


class RecoveryTest : public ::testing::Test {
protected:
    void SetUp() override {
        prefix_ = "recovery_test_" + std::to_string(::getpid()) + "_" +
                  ::testing::UnitTest::GetInstance()->current_test_info()->name();
        crashtest::RemoveDatabaseFiles(prefix_);

        // Every test starts from a database with an empty tree, created and
        // closed cleanly, so the tree's header page id is known (page 0).
        Database db(prefix_, Options());
        Transaction* txn = db.Begin();
        BPlusTree tree(db.Bpm(), kInvalidPageId, kLeafMax, kInternalMax, txn);
        header_ = tree.HeaderPageId();
        db.Commit(txn);
    }

    void TearDown() override { crashtest::RemoveDatabaseFiles(prefix_); }

    static DatabaseOptions Options(std::size_t frames = 64) {
        DatabaseOptions o;
        o.pool_frames = frames;
        return o;
    }

    // Inserts [from, to) in one committed transaction.
    void InsertCommitted(Database& db, std::int64_t from, std::int64_t to) {
        BPlusTree tree(db.Bpm(), header_);
        Transaction* txn = db.Begin();
        for (std::int64_t k = from; k < to; ++k) tree.Insert(k, V(k), txn);
        db.Commit(txn);
    }

    static KV Range(std::int64_t from, std::int64_t to) {
        KV m;
        for (std::int64_t k = from; k < to; ++k) m[k] = V(k);
        return m;
    }

    // Opens the database (= recovery) and checks contents and structure.
    RecoveryStats ExpectAfterRecovery(const KV& expected) {
        Database db(prefix_, Options());
        BPlusTree tree(db.Bpm(), header_);
        EXPECT_EQ(tree.CheckIntegrity(), "");
        EXPECT_EQ(ReadAll(tree), expected);
        return db.LastRecovery();
    }

    std::string prefix_;
    page_id_t header_ = kInvalidPageId;
};


TEST_F(RecoveryTest, CommittedTransactionSurvivesCrashWithNoPagesFlushed) {
    ASSERT_TRUE(RunInChildAndCrash(prefix_, Options(4096), [&](Database& db) {   // big pool: nothing evicted
        InsertCommitted(db, 0, 300);
    }));

    RecoveryStats stats = ExpectAfterRecovery(Range(0, 300));
    EXPECT_GT(stats.redo_applied, 0u);   // the data pages only existed in the log
    EXPECT_EQ(stats.losers, 0u);
}


TEST_F(RecoveryTest, UncommittedChangesAreUndoneEvenIfTheyReachedDisk) {
    ASSERT_TRUE(RunInChildAndCrash(prefix_, Options(16), [&](Database& db) {   // small pool: evictions
        InsertCommitted(db, 0, 200);

        BPlusTree tree(db.Bpm(), header_);
        Transaction* loser = db.Begin();
        for (std::int64_t k = 200; k < 400; ++k) tree.Insert(k, V(k), loser);
        for (std::int64_t k = 0; k < 100; ++k) tree.Remove(k, loser);
        db.Log()->FlushAll();   // all of the loser's records durable, but no COMMIT
    }));

    RecoveryStats stats = ExpectAfterRecovery(Range(0, 200));
    EXPECT_EQ(stats.losers, 1u);
    EXPECT_EQ(stats.undo_logical, 300u);   // 200 inserts + 100 removes, undone one by one
}


TEST_F(RecoveryTest, RuntimeAbortRestoresTreeExactly) {
    Database db(prefix_, Options(16));
    InsertCommitted(db, 0, 300);

    BPlusTree tree(db.Bpm(), header_);
    Transaction* txn = db.Begin();
    for (std::int64_t k = 0; k < 300; k += 2) tree.Remove(k, txn);   // merges
    for (std::int64_t k = 300; k < 500; ++k) tree.Insert(k, V(k), txn);   // splits
    db.Abort(txn);

    EXPECT_EQ(tree.CheckIntegrity(), "");
    EXPECT_EQ(ReadAll(tree), Range(0, 300));
}


// The kill comes in the middle of a split: some pages of the operation are
// in the log, the OP_END is not. Recovery must undo those page writes
// physically (before-images) before anything else.
TEST_F(RecoveryTest, CrashInTheMiddleOfASplitIsUndonePhysically) {
    DatabaseOptions o = Options();
    int page_writes_in_op = 0;
    bool armed = false;
    o.append_observer = [&](LogManager& log, const LogRecord& r) {
        if (r.type == LogRecordType::kOpEnd) page_writes_in_op = 0;
        // Two page writes inside one operation only happens in a split.
        if (r.type == LogRecordType::kPageWrite && ++page_writes_in_op == 2 && armed) {
            FlushLogAndDie(&log);
        }
    };
    ASSERT_TRUE(RunInChildAndCrash(prefix_, o, [&](Database& db) {
        InsertCommitted(db, 0, 100);

        BPlusTree tree(db.Bpm(), header_);
        Transaction* txn = db.Begin();
        armed = true;
        for (std::int64_t k = 100; k < 200; ++k) tree.Insert(k, V(k), txn);
    }));

    RecoveryStats stats = ExpectAfterRecovery(Range(0, 100));
    EXPECT_EQ(stats.losers, 1u);
    EXPECT_GE(stats.undo_physical, 2u);   // the half-done split
}


// The kill comes while a rollback is running (after 25 compensations).
// Recovery must finish the rollback without undoing anything twice.
TEST_F(RecoveryTest, CrashDuringRollbackIsCompleted) {
    DatabaseOptions o = Options();
    int clrs = 0;
    o.append_observer = [&](LogManager& log, const LogRecord& r) {
        if (r.type == LogRecordType::kClr && ++clrs == 25) FlushLogAndDie(&log);
    };
    ASSERT_TRUE(RunInChildAndCrash(prefix_, o, [&](Database& db) {
        InsertCommitted(db, 0, 100);

        BPlusTree tree(db.Bpm(), header_);
        Transaction* txn = db.Begin();
        for (std::int64_t k = 100; k < 180; ++k) tree.Insert(k, V(k), txn);
        for (std::int64_t k = 0; k < 40; ++k) tree.Remove(k, txn);
        db.Abort(txn);
    }));

    RecoveryStats stats = ExpectAfterRecovery(Range(0, 100));
    EXPECT_EQ(stats.losers, 1u);
    EXPECT_EQ(stats.undo_logical, 120u - 25u);   // only what the first rollback had not undone yet
}


// Crash during recovery itself, in the middle of the undo pass. The second
// recovery must pick up where the first one stopped.
TEST_F(RecoveryTest, CrashDuringRecoveryIsRecovered) {
    ASSERT_TRUE(RunInChildAndCrash(prefix_, Options(), [&](Database& db) {
        InsertCommitted(db, 0, 50);
        BPlusTree tree(db.Bpm(), header_);
        Transaction* loser = db.Begin();
        for (std::int64_t k = 50; k < 150; ++k) tree.Insert(k, V(k), loser);
        InsertCommitted(db, 1000, 1010);   // its commit forces the loser's records to disk too
    }));

    DatabaseOptions o = Options();
    int clrs = 0;
    o.append_observer = [&](LogManager& log, const LogRecord& r) {
        if (r.type == LogRecordType::kClr && ++clrs == 30) FlushLogAndDie(&log);
    };
    // Recovery runs inside the Database constructor and is killed after 30 undos;
    // fn is never reached.
    ASSERT_TRUE(RunInChildAndCrash(prefix_, o, [](Database&) {}));

    KV expected = Range(0, 50);
    for (std::int64_t k = 1000; k < 1010; ++k) expected[k] = V(k);
    RecoveryStats stats = ExpectAfterRecovery(expected);
    EXPECT_EQ(stats.losers, 1u);
    EXPECT_EQ(stats.undo_logical, 100u - 30u);   // the first recovery's 30 CLRs are not redone as undos
}


// A crash while appending leaves a partial record at the end of the log.
// Recovery must stop there, cut it off, and the database must keep working.
TEST_F(RecoveryTest, TornLogTailIsCutOff) {
    ASSERT_TRUE(RunInChildAndCrash(prefix_, Options(), [&](Database& db) {
        InsertCommitted(db, 0, 60);
    }));

    {   // Simulate a torn append: half of a plausible record header, then junk.
        std::ofstream wal(prefix_ + ".wal", std::ios::binary | std::ios::app);
        const char junk[] = {0x50, 0x00, 0x00, 0x00, 0x12, 0x34, 0x56, 0x78, 0x01, 0x02, 0x03};
        wal.write(junk, sizeof(junk));
    }

    {
        Database db(prefix_, Options());
        EXPECT_TRUE(db.LastRecovery().torn_tail);
        BPlusTree tree(db.Bpm(), header_);
        EXPECT_EQ(ReadAll(tree), Range(0, 60));
        InsertCommitted(db, 60, 70);   // appending after the cut works
    }
    ExpectAfterRecovery(Range(0, 70));
}


// With a checkpoint, recovery reads only the log after it, but a transaction
// that was running at the checkpoint is still undone completely (its older
// records are reached through prev_lsn).
TEST_F(RecoveryTest, LoserThatSpansACheckpointIsFullyUndone) {
    ASSERT_TRUE(RunInChildAndCrash(prefix_, Options(), [&](Database& db) {
        InsertCommitted(db, 0, 100);

        BPlusTree tree(db.Bpm(), header_);
        Transaction* loser = db.Begin();
        for (std::int64_t k = 100; k < 150; ++k) tree.Insert(k, V(k), loser);
        db.Checkpoint();                                  // loser is in the checkpoint's list
        for (std::int64_t k = 150; k < 200; ++k) tree.Insert(k, V(k), loser);
        InsertCommitted(db, 500, 510);                    // forces the log
    }));

    KV expected = Range(0, 100);
    for (std::int64_t k = 500; k < 510; ++k) expected[k] = V(k);
    RecoveryStats stats = ExpectAfterRecovery(expected);
    EXPECT_NE(stats.checkpoint_lsn, kInvalidLsn);
    EXPECT_EQ(stats.losers, 1u);
    EXPECT_EQ(stats.undo_logical, 100u);
}


// Two transactions interleaved on different keys: one commits, one does not.
TEST_F(RecoveryTest, InterleavedWinnerAndLoser) {
    ASSERT_TRUE(RunInChildAndCrash(prefix_, Options(16), [&](Database& db) {
        BPlusTree tree(db.Bpm(), header_);
        Transaction* winner = db.Begin();
        Transaction* loser = db.Begin();
        for (std::int64_t k = 0; k < 100; ++k) {
            tree.Insert(k, V(k), winner);            // keys 0..99
            tree.Insert(1000 + k, V(1000 + k), loser);   // keys 1000..1099
        }
        db.Commit(winner);
    }));

    ExpectAfterRecovery(Range(0, 100));
}


// A clean close takes a checkpoint, so reopening has nothing to redo or undo.
TEST_F(RecoveryTest, CleanShutdownNeedsNoRedo) {
    {
        Database db(prefix_, Options());
        InsertCommitted(db, 0, 100);
    }
    RecoveryStats stats = ExpectAfterRecovery(Range(0, 100));
    EXPECT_EQ(stats.redo_applied, 0u);
    EXPECT_EQ(stats.losers, 0u);
}

}  // namespace
}  // namespace minidb
