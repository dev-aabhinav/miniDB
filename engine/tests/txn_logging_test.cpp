// How transactions appear in the log (M9): read-only transactions leave no
// trace (no BEGIN, no COMMIT, no fsync); a writing transaction's first record
// is still its BEGIN; checkpoints and recovery ignore read-only transactions.
// And log truncation: a checkpoint with nothing running restarts the log.

#include <gtest/gtest.h>

#include <unistd.h>

#include <sys/stat.h>

#include <cstring>
#include <fstream>
#include <string>

#include "crash_workload.h"
#include "minidb/database.h"
#include "minidb/sql/session.h"

namespace minidb {
namespace {

class TxnLoggingTest : public ::testing::Test {
protected:
    void SetUp() override {
        prefix_ = "txn_logging_" + std::to_string(::getpid()) + "_" +
                  ::testing::UnitTest::GetInstance()->current_test_info()->name();
        crashtest::RemoveDatabaseFiles(prefix_);
    }
    void TearDown() override { crashtest::RemoveDatabaseFiles(prefix_); }

    static void Ok(sql::Session& s, const std::string& q) { ASSERT_TRUE(s.Execute(q).ok) << q; }

    static void Setup(Database& db) {
        sql::Session s(&db);
        Ok(s, "CREATE TABLE t (id INTEGER NOT NULL, v INTEGER)");
        Ok(s, "CREATE UNIQUE INDEX t_id ON t (id)");
        std::string rows;
        for (int i = 0; i < 100; ++i) rows += (i ? ", " : "") + std::string("(") + std::to_string(i) + ", " + std::to_string(i) + ")";
        Ok(s, "INSERT INTO t VALUES " + rows);
        // A second table for open readers: a SERIALIZABLE reader keeps its S
        // lock on what it read until it ends, which would block writers of t.
        Ok(s, "CREATE TABLE r (x INTEGER)");
        Ok(s, "INSERT INTO r VALUES (1), (2)");
    }

    std::string prefix_;
};


TEST_F(TxnLoggingTest, ReadOnlyTransactionsLeaveNoTraceInTheLog) {
    Database db(prefix_);
    Setup(db);
    sql::Session s(&db);
    LogManager* log = db.Log();
    const std::uint64_t records = log->NumRecords(), fsyncs = log->NumFsyncs();
    const lsn_t end = log->NextLsn();

    for (int i = 0; i < 50; ++i) Ok(s, "SELECT v FROM t WHERE id = " + std::to_string(i));
    Ok(s, "SELECT COUNT(*) FROM t");
    Ok(s, "BEGIN");
    Ok(s, "SELECT v FROM t WHERE id = 7");
    Ok(s, "COMMIT");
    Ok(s, "BEGIN");
    Ok(s, "SELECT v FROM t WHERE id = 8");
    Ok(s, "ROLLBACK");
    EXPECT_FALSE(s.Execute("SELECT nope FROM t").ok);   // a failed statement rolls back a read-only txn

    EXPECT_EQ(log->NumRecords(), records);
    EXPECT_EQ(log->NumFsyncs(), fsyncs);
    EXPECT_EQ(log->NextLsn(), end);

    // A write is logged and made durable as before: BEGIN, its changes, COMMIT, one fsync.
    Ok(s, "INSERT INTO t VALUES (1000, 1)");
    EXPECT_GE(log->NumRecords(), records + 3);
    EXPECT_EQ(log->NumFsyncs(), fsyncs + 1);
}


// The log still looks as if BEGIN came first: walking a committed
// transaction's chain backwards from its COMMIT ends at its BEGIN.
TEST_F(TxnLoggingTest, AWritingTransactionStillStartsWithBegin) {
    Database db(prefix_);
    Setup(db);
    sql::Session s(&db);
    Ok(s, "BEGIN");
    Ok(s, "SELECT v FROM t WHERE id = 3");             // reads first: still nothing logged
    const lsn_t before_write = db.Log()->NextLsn();
    Ok(s, "UPDATE t SET v = 30 WHERE id = 3");
    Ok(s, "COMMIT");

    std::optional<LogRecord> r = db.Log()->ReadRecord(before_write);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->type, LogRecordType::kBegin);          // written just before the first change
    EXPECT_EQ(r->prev_lsn, kInvalidLsn);
    const txn_id_t id = r->txn_id;
    // Follow the chain from the newest record of that transaction back to BEGIN.
    lsn_t lsn = before_write;
    lsn_t last = kInvalidLsn;
    for (lsn_t at = before_write; at < db.Log()->NextLsn();) {
        std::optional<LogRecord> x = db.Log()->ReadRecord(at);
        ASSERT_TRUE(x.has_value());
        if (x->txn_id == id) last = at;
        at += x->size;
    }
    std::optional<LogRecord> commit = db.Log()->ReadRecord(last);
    ASSERT_TRUE(commit.has_value());
    EXPECT_EQ(commit->type, LogRecordType::kCommit);
    int steps = 0;
    for (lsn = last; lsn != kInvalidLsn; ++steps) {
        std::optional<LogRecord> x = db.Log()->ReadRecord(lsn);
        ASSERT_TRUE(x.has_value());
        EXPECT_EQ(x->txn_id, id);
        if (x->prev_lsn == kInvalidLsn) {
            EXPECT_EQ(x->type, LogRecordType::kBegin);
        }
        lsn = x->prev_lsn;
    }
    EXPECT_GE(steps, 3);
}


// A checkpoint lists only transactions with records in the log: an open
// read-only transaction has nothing to undo.
TEST_F(TxnLoggingTest, CheckpointsListOnlyTransactionsThatWrote) {
    Database db(prefix_);
    Setup(db);
    sql::Session reader(&db), writer(&db);
    Ok(reader, "BEGIN");
    Ok(reader, "SELECT COUNT(*) FROM r");
    lsn_t c1 = db.Checkpoint();
    std::optional<LogRecord> ck = db.Log()->ReadRecord(c1);
    ASSERT_TRUE(ck.has_value());
    EXPECT_TRUE(ck->active_txns.empty());

    Ok(writer, "BEGIN");
    Ok(writer, "INSERT INTO t VALUES (500, 5)");
    lsn_t c2 = db.Checkpoint();
    ck = db.Log()->ReadRecord(c2);
    ASSERT_TRUE(ck.has_value());
    ASSERT_EQ(ck->active_txns.size(), 1u);              // only the writer
    Ok(writer, "COMMIT");
    Ok(reader, "COMMIT");
}


// Crash with a read-only transaction and a writing one open: recovery rolls
// back only the writer, keeps everything committed, and ignores the reader.
TEST_F(TxnLoggingTest, RecoveryIgnoresOpenReadOnlyTransactions) {
    DatabaseOptions o;
    ASSERT_TRUE(crashtest::RunInChildAndCrash(prefix_, o, [](Database& db) {
        Setup(db);
        sql::Session reader(&db), loser(&db);
        Ok(reader, "BEGIN");
        Ok(reader, "SELECT COUNT(*) FROM r");
        Ok(loser, "BEGIN");
        Ok(loser, "DELETE FROM t WHERE id < 50");
        Ok(reader, "SELECT x FROM r WHERE x = 2");
        crashtest::FlushLogAndDie(db.Log());            // the loser's changes are durable in the log
    }));
    Database db(prefix_);
    EXPECT_EQ(db.LastRecovery().losers, 1u);
    sql::Session s(&db);
    sql::QueryResult r = s.Execute("SELECT COUNT(*) FROM t");
    ASSERT_TRUE(r.ok);
    EXPECT_EQ(r.rows[0][0].integer, 100);              // the DELETE was rolled back
}


std::uint64_t FileSize(const std::string& path) {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0 ? static_cast<std::uint64_t>(st.st_size) : 0;
}

std::int64_t CountRows(Database& db) {
    sql::Session s(&db);
    sql::QueryResult r = s.Execute("SELECT COUNT(*) FROM t");
    return r.ok ? r.rows[0][0].integer : -1;
}


// A checkpoint with no transaction running shrinks the log to one record; LSNs
// keep growing, and everything is still there after a reopen.
TEST_F(TxnLoggingTest, AQuietCheckpointTruncatesTheLog) {
    lsn_t end_before = 0;
    {
        Database db(prefix_);
        Setup(db);
        sql::Session s(&db);
        for (int i = 100; i < 400; ++i) Ok(s, "INSERT INTO t VALUES (" + std::to_string(i) + ", 1)");
        const std::uint64_t big = FileSize(prefix_ + ".wal");
        EXPECT_GT(big, 100'000u);
        const std::uint64_t truncations = db.Log()->Truncations();
        lsn_t ck = db.Checkpoint();
        EXPECT_EQ(db.Log()->Truncations(), truncations + 1);
        EXPECT_EQ(db.Log()->FirstLsn(), ck);                       // the checkpoint is the first record
        EXPECT_LT(FileSize(prefix_ + ".wal"), 200u);               // header + one checkpoint record
        EXPECT_EQ(db.Log()->NextLsn(), LogManager::EndLsnOf(prefix_ + ".wal"));
        EXPECT_GT(ck, big);                                        // LSNs did not restart
        Ok(s, "UPDATE t SET v = 2 WHERE id = 5");                  // appends continue after it
        end_before = db.Log()->NextLsn();
    }
    Database db(prefix_);
    EXPECT_GE(db.Log()->FirstLsn(), end_before);                  // closing checkpointed and truncated again
    EXPECT_EQ(CountRows(db), 400);
    sql::Session s(&db);
    EXPECT_EQ(s.Execute("SELECT v FROM t WHERE id = 5").rows[0][0].integer, 2);
}


// With a writer running, the checkpoint keeps the log (the writer's records
// may be needed for undo); the next quiet checkpoint truncates.
TEST_F(TxnLoggingTest, ABusyCheckpointKeepsTheLog) {
    Database db(prefix_);
    Setup(db);
    sql::Session writer(&db), reader(&db);
    Ok(writer, "BEGIN");
    Ok(writer, "INSERT INTO t VALUES (900, 9)");
    Ok(reader, "BEGIN");
    Ok(reader, "SELECT COUNT(*) FROM r");                          // read-only: does not block truncation
    const lsn_t first = db.Log()->FirstLsn();
    const std::uint64_t truncations = db.Log()->Truncations();
    db.Checkpoint();
    EXPECT_EQ(db.Log()->FirstLsn(), first);
    EXPECT_EQ(db.Log()->Truncations(), truncations);
    Ok(writer, "ROLLBACK");
    lsn_t ck = db.Checkpoint();                                    // the reader is still open
    EXPECT_EQ(db.Log()->FirstLsn(), ck);
    EXPECT_EQ(db.Log()->Truncations(), truncations + 1);
    Ok(reader, "COMMIT");
}


// A crash at each step of the switch to the new log: after writing the new
// file (step 1) and right after the rename (step 2). Either way nothing is
// lost, the leftover temporary file is cleaned up, and the database works.
TEST_F(TxnLoggingTest, ACrashDuringTruncationLosesNothing) {
    for (int step : {1, 2}) {
        crashtest::RemoveDatabaseFiles(prefix_);
        {
            DatabaseOptions plain;
            plain.truncate_log = false;   // set up without truncating, so the crash hits the one below
            Database db(prefix_, plain);
            Setup(db);
        }
        DatabaseOptions o;
        o.restart_observer = [step](int at) {
            if (at == step) ::kill(::getpid(), SIGKILL);
        };
        // The Database constructor's checkpoint truncates: it dies there.
        ASSERT_TRUE(crashtest::RunInChildAndCrash(prefix_, o, [](Database&) {})) << "step " << step;
        if (step == 1) {
            EXPECT_TRUE(std::ifstream(prefix_ + ".wal.tmp").good());   // the half-done switch left it
        }
        {
            // Opening the log alone (no checkpoint, which would overwrite the
            // file anyway) removes the leftover.
            LogManager log(prefix_ + ".wal");
            EXPECT_FALSE(std::ifstream(prefix_ + ".wal.tmp").good()) << "step " << step;
        }
        Database db(prefix_);
        EXPECT_EQ(CountRows(db), 100) << "step " << step;
        sql::Session s(&db);
        Ok(s, "INSERT INTO t VALUES (100, 1)");
        EXPECT_EQ(CountRows(db), 101) << "step " << step;
    }
}


// Logs written before M9 (format version 1: 16-byte header, LSN = offset)
// are read as they are.
TEST_F(TxnLoggingTest, VersionOneLogsAreStillRead) {
    const std::string path = prefix_ + "_v1.wal";
    std::vector<char> bytes(LogManager::kLogFileHeaderSizeV1, '\0');
    std::memcpy(bytes.data(), "MDBWAL01", 8);
    bytes[8] = 1;
    LogRecord begin;
    begin.type = LogRecordType::kBegin;
    begin.txn_id = 7;
    begin.lsn = LogManager::kLogFileHeaderSizeV1;
    SerializeLogRecord(begin, &bytes);
    {
        std::ofstream out(path, std::ios::binary);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    {
        LogManager log(path);
        EXPECT_EQ(log.FirstLsn(), LogManager::kLogFileHeaderSizeV1);
        std::optional<LogRecord> r = log.ReadRecord(LogManager::kLogFileHeaderSizeV1);
        ASSERT_TRUE(r.has_value());
        EXPECT_EQ(r->txn_id, 7u);
        LogRecord commit;
        commit.type = LogRecordType::kCommit;
        lsn_t lsn = log.Append(commit, nullptr);
        EXPECT_EQ(lsn, LogManager::kLogFileHeaderSizeV1 + begin.size);
        log.FlushAll();
        EXPECT_EQ(FileSize(path), lsn + commit.size);              // still LSN = offset
    }
    std::remove(path.c_str());
}


// Transaction ids are never reused, even when the log that recorded them has
// been truncated away: every checkpoint record carries the next id.
TEST_F(TxnLoggingTest, TransactionIdsAreNotReusedAfterTruncation) {
    txn_id_t highest = 0;
    {
        Database db(prefix_);
        Setup(db);
        for (int i = 0; i < 5; ++i) {
            Transaction* t = db.Begin();
            highest = t->id;
            db.Commit(t);
        }
    }   // closing checkpoints: the log now holds only that checkpoint
    {
        Database db(prefix_);
        Transaction* t = db.Begin();
        EXPECT_GT(t->id, highest);
        highest = t->id;
        db.Commit(t);
    }
    // Without a master record recovery scans the whole (truncated) log; the
    // checkpoint record it meets must still supply the next id.
    std::remove((prefix_ + ".master").c_str());
    Database db(prefix_);
    Transaction* t = db.Begin();
    EXPECT_GT(t->id, highest);
    db.Commit(t);
}

}  // namespace
}  // namespace minidb
