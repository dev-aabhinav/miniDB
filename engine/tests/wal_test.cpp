#include <gtest/gtest.h>

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "minidb/b_plus_tree_page.h"
#include "minidb/buffer_pool_manager.h"
#include "minidb/crc32.h"
#include "minidb/log_manager.h"
#include "minidb/log_record.h"
#include "minidb/page_guard.h"
#include "minidb/page_header.h"

namespace minidb {
namespace {

class WalTest : public ::testing::Test {
protected:
    void SetUp() override {
        prefix_ = "wal_test_" + std::to_string(::getpid()) + "_" +
                  ::testing::UnitTest::GetInstance()->current_test_info()->name();
        Cleanup();
    }
    void TearDown() override { Cleanup(); }
    void Cleanup() {
        std::remove((prefix_ + ".wal").c_str());
        std::remove((prefix_ + ".db").c_str());
    }
    std::string prefix_;
};


LogRecord PageWrite(page_id_t page, std::uint16_t offset, std::vector<char> before, std::vector<char> after) {
    LogRecord r;
    r.type = LogRecordType::kPageWrite;
    r.page_id = page;
    r.offset = offset;
    r.before = std::move(before);
    r.after = std::move(after);
    return r;
}


// ---------------------------------------------------------------
// CRC and record format
// ---------------------------------------------------------------

TEST(Crc32Test, StandardCheckValue) {
    // The published check value of CRC-32/ISO-HDLC (zlib's crc32).
    EXPECT_EQ(Crc32("123456789", 9), 0xCBF43926u);
    EXPECT_EQ(Crc32("", 0), 0u);
}


TEST(LogRecordTest, EveryTypeRoundTrips) {
    std::vector<LogRecord> records;

    LogRecord begin;
    begin.type = LogRecordType::kBegin;
    records.push_back(begin);

    records.push_back(PageWrite(7, 24, {'a', 'b', 'c'}, {'x', 'y', 'z'}));

    LogRecord clr_page;
    clr_page.type = LogRecordType::kClrPage;
    clr_page.page_id = 9;
    clr_page.offset = 100;
    clr_page.after = {'q', 'r'};
    clr_page.undo_next = 1234;
    records.push_back(clr_page);

    LogRecord op;
    op.type = LogRecordType::kOpEnd;
    op.op = OpKind::kRemove;
    op.op_page = 3;
    op.key = EncodeInt64Key(-42);
    op.value = 99;
    op.undo_next = 77;
    records.push_back(op);

    LogRecord op_long = op;   // an index key: any size up to kMaxKeySize
    op_long.op = OpKind::kInsert;
    op_long.key = std::string(40, 'k') + std::string(3, '\0');
    records.push_back(op_long);

    LogRecord clr;
    clr.type = LogRecordType::kClr;
    clr.undo_next = 55;
    records.push_back(clr);

    LogRecord ckpt;
    ckpt.type = LogRecordType::kCheckpoint;
    ckpt.active_txns = {{4, 400}, {9, 900}};
    ckpt.next_txn_id = 10;
    records.push_back(ckpt);

    for (LogRecord& r : records) {
        r.lsn = 160;
        r.prev_lsn = 80;
        r.txn_id = 5;

        std::vector<char> bytes;
        SerializeLogRecord(r, &bytes);
        ASSERT_EQ(bytes.size(), r.size);

        std::optional<LogRecord> back = DeserializeLogRecord(bytes.data(), bytes.size());
        ASSERT_TRUE(back.has_value()) << ToString(r.type);
        EXPECT_EQ(back->type, r.type);
        EXPECT_EQ(back->lsn, 160u);
        EXPECT_EQ(back->prev_lsn, 80u);
        EXPECT_EQ(back->txn_id, 5u);
        EXPECT_EQ(back->page_id, r.page_id);
        EXPECT_EQ(back->offset, r.offset);
        EXPECT_EQ(back->before, r.before);
        EXPECT_EQ(back->after, r.after);
        EXPECT_EQ(back->undo_next, r.undo_next);
        EXPECT_EQ(back->key, r.key);
        EXPECT_EQ(back->op, r.op);
        EXPECT_EQ(back->op_page, r.op_page);
        EXPECT_EQ(back->value, r.value);
        EXPECT_EQ(back->active_txns, r.active_txns);
        EXPECT_EQ(back->next_txn_id, r.next_txn_id);
    }
}


// A crash can leave half a record, or a record whose bytes did not all reach
// the disk. Every such case must be rejected, never decoded as garbage.
TEST(LogRecordTest, DamagedRecordsAreRejected) {
    LogRecord r = PageWrite(1, 8, std::vector<char>(100, 'a'), std::vector<char>(100, 'b'));
    r.lsn = 16;
    std::vector<char> bytes;
    SerializeLogRecord(r, &bytes);

    // Truncated anywhere.
    for (std::size_t len : {std::size_t{0}, std::size_t{10}, kLogRecordHeaderSize, bytes.size() - 1}) {
        EXPECT_FALSE(DeserializeLogRecord(bytes.data(), len).has_value()) << "length " << len;
    }

    // One flipped bit anywhere (header or payload) breaks the CRC.
    for (std::size_t pos : {std::size_t{8}, std::size_t{33}, std::size_t{60}, bytes.size() - 1}) {
        std::vector<char> damaged = bytes;
        damaged[pos] ^= 0x01;
        EXPECT_FALSE(DeserializeLogRecord(damaged.data(), damaged.size()).has_value()) << "byte " << pos;
    }

    // Zero-filled tail (what a file extended by a crash often contains).
    std::vector<char> zeros(200, 0);
    EXPECT_FALSE(DeserializeLogRecord(zeros.data(), zeros.size()).has_value());
}


// ---------------------------------------------------------------
// LogManager
// ---------------------------------------------------------------

TEST_F(WalTest, AppendAssignsGrowingLsnsAndChainsTransactions) {
    LogManager log(prefix_ + ".wal");
    Transaction txn(1);

    LogRecord a;
    a.type = LogRecordType::kBegin;
    LogRecord b = PageWrite(2, 8, {'1'}, {'2'});

    lsn_t la = log.Append(a, &txn);
    lsn_t lb = log.Append(b, &txn);

    EXPECT_EQ(la, LogManager::kLogFileHeaderSize);   // first record right after the file header
    EXPECT_EQ(lb, la + a.size);
    EXPECT_EQ(b.prev_lsn, la);                       // chained to the transaction's previous record
    EXPECT_EQ(txn.prev_lsn, lb);
    EXPECT_EQ(b.txn_id, 1u);
}


TEST_F(WalTest, ReadsFromBufferAndFromFile) {
    LogManager log(prefix_ + ".wal");
    LogRecord r = PageWrite(4, 30, {'o', 'l', 'd'}, {'n', 'e', 'w'});
    lsn_t lsn = log.Append(r, nullptr);

    // Not flushed yet: served from the in-memory buffer.
    EXPECT_LT(log.DurableEnd(), log.NextLsn());
    std::optional<LogRecord> from_buffer = log.ReadRecord(lsn);
    ASSERT_TRUE(from_buffer.has_value());
    EXPECT_EQ(from_buffer->after, r.after);

    log.FlushAll();
    EXPECT_EQ(log.DurableEnd(), log.NextLsn());
    std::optional<LogRecord> from_file = log.ReadRecord(lsn);
    ASSERT_TRUE(from_file.has_value());
    EXPECT_EQ(from_file->before, r.before);

    EXPECT_FALSE(log.ReadRecord(lsn + 1).has_value());   // not a record boundary
    EXPECT_FALSE(log.ReadRecord(log.NextLsn()).has_value());
}


TEST_F(WalTest, FlushUntilSyncsOnlyWhenNeeded) {
    LogManager log(prefix_ + ".wal");
    LogRecord r = PageWrite(1, 8, {'a'}, {'b'});
    lsn_t lsn = log.Append(r, nullptr);
    std::uint64_t fsyncs = log.NumFsyncs();

    log.FlushUntil(lsn);
    EXPECT_EQ(log.NumFsyncs(), fsyncs + 1);
    EXPECT_GT(log.DurableEnd(), lsn);

    log.FlushUntil(lsn);                      // already durable
    EXPECT_EQ(log.NumFsyncs(), fsyncs + 1);
}


// The durable observer (used by crash tests to know which log bytes survive a
// power cut) must hear about new durable bytes BEFORE any thread can see them
// through DurableEnd(). Otherwise another thread's FlushUntil takes the fast
// path, its commit is acknowledged, and a kill before the observer runs makes
// the crash test cut away a commit it counts as finished. Here one thread is
// held inside the observer while another asks for an already-written LSN:
// if that FlushUntil returns, the observer must already cover it.
TEST_F(WalTest, ObserverHearsOfDurableBytesBeforeOtherThreads) {
    LogManager log(prefix_ + ".wal");
    std::atomic<bool> armed{false};   // setting an observer calls it once at once: not that call
    std::atomic<bool> in_observer{false};
    std::atomic<bool> release{false};
    log.SetDurableObserver([&](lsn_t) {
        if (!armed.load()) return;
        in_observer.store(true);
        while (!release.load()) {
            std::this_thread::yield();
        }
    });
    LogRecord r = PageWrite(1, 8, {'a'}, {'b'});
    lsn_t lsn = log.Append(r, nullptr);

    armed.store(true);
    std::thread flusher([&] { log.FlushUntil(lsn); });   // blocks inside the observer
    while (!in_observer.load()) {
        std::this_thread::yield();
    }

    std::atomic<bool> returned{false};
    std::thread second([&] {
        log.FlushUntil(lsn);   // must wait: the observer has not finished
        returned.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));   // time to return wrongly
    bool returned_early = returned.load();
    release.store(true);
    flusher.join();
    second.join();
    EXPECT_FALSE(returned_early) << "FlushUntil returned while the observer was still running";
}


TEST_F(WalTest, ReopenedLogKeepsRecords) {
    lsn_t lsn;
    {
        LogManager log(prefix_ + ".wal");
        LogRecord r = PageWrite(3, 8, {'x'}, {'y'});
        lsn = log.Append(r, nullptr);
    }   // destructor flushes
    LogManager log(prefix_ + ".wal");
    std::optional<LogRecord> r = log.ReadRecord(lsn);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->page_id, 3);
}


TEST_F(WalTest, TruncateCutsTheTailAndAppendingContinues) {
    LogManager log(prefix_ + ".wal");
    LogRecord a = PageWrite(1, 8, {'a'}, {'b'});
    LogRecord b = PageWrite(2, 8, {'c'}, {'d'});
    log.Append(a, nullptr);
    lsn_t lb = log.Append(b, nullptr);
    log.FlushAll();

    log.TruncateTo(lb);
    EXPECT_EQ(log.NextLsn(), lb);
    EXPECT_FALSE(log.ReadRecord(lb).has_value());

    LogRecord c = PageWrite(3, 8, {'e'}, {'f'});
    EXPECT_EQ(log.Append(c, nullptr), lb);
}


// ---------------------------------------------------------------
// PageGuard logging and the WAL rule
// ---------------------------------------------------------------

TEST_F(WalTest, BeginWriteLogsExactlyTheChangedBytes) {
    DiskManager dm(prefix_ + ".db");
    LogManager log(prefix_ + ".wal");
    BufferPoolManager bpm(4, &dm, ReplacementPolicy::kLRU, &log);
    Transaction txn(1);

    page_id_t pid;
    {
        PageGuard g = NewPageGuard(&bpm, &pid);
        g.BeginWrite(&txn);
        std::memcpy(g.Data() + 100, "hello", 5);
        std::memcpy(g.Data() + 200, "world", 5);
    }

    std::optional<LogRecord> r = log.ReadRecord(txn.prev_lsn);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->type, LogRecordType::kPageWrite);
    EXPECT_EQ(r->page_id, pid);
    EXPECT_EQ(r->offset, 100);                 // first changed byte
    EXPECT_EQ(r->after.size(), 105u);          // up to and including the last changed byte (204)
    EXPECT_EQ(std::string(r->after.data(), 5), "hello");
    EXPECT_EQ(r->before, std::vector<char>(105, 0));

    Page* page = bpm.FetchPage(pid);
    EXPECT_EQ(GetPageLsn(page->GetData()), r->lsn);   // page stamped with its record's LSN
    bpm.UnpinPage(pid, false);
}


TEST_F(WalTest, UnchangedPageProducesNoRecord) {
    DiskManager dm(prefix_ + ".db");
    LogManager log(prefix_ + ".wal");
    BufferPoolManager bpm(4, &dm, ReplacementPolicy::kLRU, &log);
    Transaction txn(1);

    page_id_t pid;
    { PageGuard g = NewPageGuard(&bpm, &pid); g.BeginWrite(&txn); }
    EXPECT_EQ(log.NumRecords(), 0u);
}


TEST_F(WalTest, UnloggedWritesAreRefusedUnderWal) {
    DiskManager dm(prefix_ + ".db");
    LogManager log(prefix_ + ".wal");
    BufferPoolManager bpm(4, &dm, ReplacementPolicy::kLRU, &log);

    page_id_t pid;
    PageGuard g = NewPageGuard(&bpm, &pid);
    EXPECT_THROW(g.MarkDirty(), std::logic_error);         // change without BeginWrite
    EXPECT_THROW(g.BeginWrite(nullptr), std::logic_error); // logged write without a transaction
}


// The WAL rule: when a dirty page is written to the data file (here: evicted
// from a 1-frame pool), the log must already be durable up to its page LSN.
TEST_F(WalTest, EvictingADirtyPageForcesTheLogFirst) {
    DiskManager dm(prefix_ + ".db");
    LogManager log(prefix_ + ".wal");
    BufferPoolManager bpm(1, &dm, ReplacementPolicy::kLRU, &log);
    Transaction txn(1);

    page_id_t p0;
    {
        PageGuard g = NewPageGuard(&bpm, &p0);
        g.BeginWrite(&txn);
        std::memcpy(g.Data() + 64, "dirty", 5);
    }
    lsn_t page_lsn = txn.prev_lsn;
    EXPECT_LE(log.DurableEnd(), page_lsn);   // record only in the log buffer so far

    page_id_t p1;
    bpm.NewPage(&p1);                         // evicts p0, which is dirty
    bpm.UnpinPage(p1, false);

    EXPECT_GT(log.DurableEnd(), page_lsn);    // log was forced before the page write
    EXPECT_EQ(bpm.WalForcedFlushes(), 1u);
}

}  // namespace
}  // namespace minidb
