// Engine event log (M7).

#include <gtest/gtest.h>

#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <thread>

#include "crash_workload.h"
#include "minidb/database.h"
#include "minidb/events.h"
#include "minidb/sql/session.h"

namespace minidb {
namespace {

TEST(EventLogTest, ReadersSeeEventsInOrderAndKnowWhatTheyMissed) {
    EventLog log;
    EXPECT_EQ(log.LastSeq(), 0u);
    for (int i = 0; i < 10; ++i) log.Publish(EventType::kSplit, i);
    std::vector<Event> e = log.Since(0, 100);
    ASSERT_EQ(e.size(), 10u);
    EXPECT_EQ(e[0].seq, 1u);
    EXPECT_EQ(e[9].a, 9);
    EXPECT_EQ(log.Since(7, 100).size(), 3u);
    EXPECT_EQ(log.Since(0, 4).size(), 4u);   // at most `max`

    // A reader that fell behind by more than the capacity gets the newest
    // kCapacity events and the number it missed.
    for (std::size_t i = 0; i < EventLog::kCapacity + 50; ++i) log.Publish(EventType::kEvict);
    std::uint64_t missed = 0;
    std::vector<Event> late = log.Since(5, EventLog::kCapacity * 2, &missed);
    EXPECT_EQ(late.size(), EventLog::kCapacity);
    EXPECT_EQ(late.back().seq, log.LastSeq());
    EXPECT_EQ(missed, log.LastSeq() - EventLog::kCapacity - 5);
    EXPECT_EQ(log.Count(EventType::kSplit), 10u);
}


TEST(EventLogTest, ConcurrentPublishersNeverLoseOrDuplicateSequenceNumbers) {
    EventLog log;
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < 500; ++i) log.Publish(EventType::kTxnCommit);
        });
    }
    for (auto& th : threads) th.join();
    std::vector<Event> all = log.Since(0, 10000);
    ASSERT_EQ(all.size(), 2000u);
    for (std::size_t i = 0; i < all.size(); ++i) EXPECT_EQ(all[i].seq, i + 1);
}


// Real activity produces the expected events: splits while a table's index
// grows, commits, evictions with a small pool, checkpoints.
TEST(EventLogTest, EngineActivityIsPublished) {
    std::string prefix = "events_test_" + std::to_string(::getpid());
    crashtest::RemoveDatabaseFiles(prefix);
    {
        DatabaseOptions o;
        o.pool_frames = 16;
        Database db(prefix, o);
        sql::Session s(&db);
        ASSERT_TRUE(s.Execute("CREATE TABLE t (id INTEGER NOT NULL, pad VARCHAR(100))").ok);
        ASSERT_TRUE(s.Execute("CREATE UNIQUE INDEX t_id ON t (id)").ok);
        std::string rows;
        for (int i = 0; i < 2000; ++i) {
            rows += (i ? ", " : "") + std::string("(") + std::to_string(i) + ", '" + std::string(90, 'p') + "')";
        }
        ASSERT_TRUE(s.Execute("INSERT INTO t VALUES " + rows).ok);
        EventLog* ev = db.Events();
        EXPECT_GT(ev->Count(EventType::kSplit), 0u);
        EXPECT_GT(ev->Count(EventType::kNewRoot), 0u);
        EXPECT_GT(ev->Count(EventType::kTxnCommit), 0u);
        EXPECT_GT(ev->Count(EventType::kEvict), 0u);       // 16 frames, ~60 heap pages
        EXPECT_GT(ev->Count(EventType::kLogFlush), 0u);
        std::uint64_t before = ev->Count(EventType::kCheckpoint);
        db.Checkpoint();
        EXPECT_EQ(ev->Count(EventType::kCheckpoint), before + 1);
        ASSERT_TRUE(s.Execute("DELETE FROM t").ok);
        EXPECT_GT(ev->Count(EventType::kMerge), 0u);
        EXPECT_FALSE(db.Log()->RecentLsns().empty());
        EXPECT_EQ(db.Bpm()->Snapshot().size(), 16u);
    }
    crashtest::RemoveDatabaseFiles(prefix);
}


// The dashboard polls the buffer pool while queries run. Snapshot must not
// read a page that another thread is writing (a data race: TSan checks this).
TEST(EventLogTest, PoolSnapshotsWhileWritersRun) {
    std::string prefix = "events_snapshot_" + std::to_string(::getpid());
    crashtest::RemoveDatabaseFiles(prefix);
    {
        DatabaseOptions o;
        o.pool_frames = 32;
        Database db(prefix, o);
        sql::Session s(&db);
        ASSERT_TRUE(s.Execute("CREATE TABLE t (id INTEGER NOT NULL, pad VARCHAR(100))").ok);
        ASSERT_TRUE(s.Execute("CREATE UNIQUE INDEX t_id ON t (id)").ok);
        std::atomic<bool> done{false};
        std::thread viewer([&] {
            while (!done) {
                for (const auto& f : db.Bpm()->Snapshot()) {
                    EXPECT_TRUE(f.page_id == kInvalidPageId || f.page_id >= 0);
                }
            }
        });
        for (int batch = 0; batch < 10; ++batch) {
            std::string rows;
            for (int i = 0; i < 100; ++i) {
                int id = batch * 100 + i;
                rows += (i ? ", " : "") + std::string("(") + std::to_string(id) + ", '" + std::string(90, 'p') + "')";
            }
            ASSERT_TRUE(s.Execute("INSERT INTO t VALUES " + rows).ok);
        }
        done = true;
        viewer.join();
    }
    crashtest::RemoveDatabaseFiles(prefix);
}

// The server starts other programs (the crash lab's worker). None of them
// may inherit the database's files: every descriptor the engine opens is
// close-on-exec. Checked on the open database through /proc/self/fd.
TEST(DatabaseFilesTest, AreClosedOnExec) {
    std::string prefix = "events_cloexec_" + std::to_string(::getpid());
    crashtest::RemoveDatabaseFiles(prefix);
    {
        Database db(prefix);
        int checked = 0;
        for (int fd = 0; fd < 1024; ++fd) {
            char link[64];
            char target[4096];
            std::snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
            ssize_t n = ::readlink(link, target, sizeof(target) - 1);
            if (n <= 0) continue;
            target[n] = '\0';
            if (std::string(target).find(prefix) == std::string::npos) continue;
            EXPECT_TRUE(::fcntl(fd, F_GETFD) & FD_CLOEXEC) << target;
            ++checked;
        }
        EXPECT_GE(checked, 2);   // at least the data file and the log
    }
    crashtest::RemoveDatabaseFiles(prefix);
}

}  // namespace
}  // namespace minidb
