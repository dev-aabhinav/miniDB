// Slotted pages and the table heap (M5).

#include <gtest/gtest.h>

#include <unistd.h>

#include <map>
#include <random>
#include <set>
#include <string>

#include "crash_workload.h"
#include "minidb/database.h"
#include "minidb/slotted_page.h"
#include "minidb/table_heap.h"

namespace minidb {
namespace {

using crashtest::FlushLogAndDie;
using crashtest::RemoveDatabaseFiles;
using crashtest::RunInChildAndCrash;

struct alignas(8) PageBuffer {
    char bytes[kPageSize] = {};
};


// ---------------------------------------------------------------
// SlottedPage
// ---------------------------------------------------------------

TEST(SlottedPageTest, InsertUntilFullThenRowsReadBack) {
    PageBuffer buf;
    SlottedPage p(buf.bytes);
    p.Init();
    EXPECT_EQ(p.FreeSpace(), kPageSize - kSlottedPrefixSize);

    // Each 92-byte row costs 92 + 8 (deleted_by) + 4 (slot) = 104 bytes:
    // (4096 - 24) / 104 = 39 rows fit.
    std::string row(92, 'r');
    int n = 0;
    while (p.Insert(row) >= 0) ++n;
    EXPECT_EQ(n, 39);
    EXPECT_EQ(p.NumSlots(), 39);
    for (std::uint16_t s = 0; s < 39; ++s) {
        EXPECT_EQ(p.State(s), SlottedPage::SlotState::kLive);
        EXPECT_EQ(p.Row(s), row);
    }
    EXPECT_EQ(p.Insert(std::string(kMaxRowSize + 1, 'x')), -1);
}


TEST(SlottedPageTest, FreedSpaceIsReusedThroughCompactionWithStableSlots) {
    PageBuffer buf;
    SlottedPage p(buf.bytes);
    p.Init();
    std::vector<std::string> rows;
    for (int i = 0; i < 20; ++i) {
        rows.push_back(std::string(150 + i, static_cast<char>('a' + i)));
        ASSERT_EQ(p.Insert(rows.back()), i);
    }
    // Free every other row: the space is there, but in pieces.
    for (std::uint16_t s = 0; s < 20; s += 2) p.Free(s);
    // A row bigger than any single hole forces a compaction; it gets the
    // lowest free slot, 0.
    std::string big(1200, 'Z');
    ASSERT_EQ(p.Insert(big), 0);
    EXPECT_EQ(p.Row(0), big);
    for (std::uint16_t s = 1; s < 20; s += 2) {
        EXPECT_EQ(p.Row(s), rows[s]) << "slot " << s << " must keep its row after compaction";
    }
}


TEST(SlottedPageTest, TombstonesUnmarkAndReclaim) {
    PageBuffer buf;
    SlottedPage p(buf.bytes);
    p.Init();
    for (int i = 0; i < 4; ++i) p.Insert("row" + std::to_string(i));

    EXPECT_TRUE(p.MarkDeleted(1, 7));
    EXPECT_FALSE(p.MarkDeleted(1, 8));   // already a tombstone
    EXPECT_TRUE(p.MarkDeleted(2, 9));
    EXPECT_EQ(p.State(1), SlottedPage::SlotState::kTombstone);
    EXPECT_EQ(p.DeletedBy(1), 7u);
    EXPECT_EQ(p.Row(1), "row1");         // bytes kept for rollback

    EXPECT_TRUE(p.Unmark(2));            // txn 9 rolled back
    EXPECT_EQ(p.State(2), SlottedPage::SlotState::kLive);
    EXPECT_FALSE(p.Unmark(2));

    // Only finished deleters' tombstones go.
    EXPECT_TRUE(p.MarkDeleted(3, 8));
    EXPECT_EQ(p.ReclaimTombstones([](std::uint64_t t) { return t == 7; }), 1);
    EXPECT_EQ(p.State(1), SlottedPage::SlotState::kFree);
    EXPECT_EQ(p.State(3), SlottedPage::SlotState::kTombstone);
}


TEST(SlottedPageTest, CompactionDropsOnlyTrailingFreeSlots) {
    PageBuffer buf;
    SlottedPage p(buf.bytes);
    p.Init();
    for (int i = 0; i < 5; ++i) p.Insert("x" + std::to_string(i));
    p.Free(1);
    p.Free(3);
    p.Free(4);
    p.Compact();
    EXPECT_EQ(p.NumSlots(), 3);   // 3 and 4 dropped; 1 must stay (slot 2 is after it)
    EXPECT_EQ(p.Row(2), "x2");
    EXPECT_EQ(p.Insert("new"), 1);
}


// Random inserts (random sizes) and frees against a model; after every
// step every live row must read back exactly and FreeSpace must match the
// arithmetic.
TEST(SlottedPageTest, RandomOperationsMatchAModel) {
    PageBuffer buf;
    SlottedPage p(buf.bytes);
    p.Init();
    std::mt19937_64 rng(3);
    std::map<std::uint16_t, std::string> model;
    for (int step = 0; step < 5000; ++step) {
        if (model.empty() || rng() % 3 != 0) {
            std::string row(rng() % 300, static_cast<char>('a' + step % 26));
            int slot = p.Insert(row);
            if (slot >= 0) {
                ASSERT_EQ(model.count(static_cast<std::uint16_t>(slot)), 0u) << "slot reused while in use";
                model[static_cast<std::uint16_t>(slot)] = row;
            }
        } else {
            auto it = model.begin();
            std::advance(it, static_cast<long>(rng() % model.size()));
            p.Free(it->first);
            model.erase(it);
        }
        std::size_t used = 0;
        for (const auto& [s, row] : model) {
            ASSERT_EQ(p.Row(s), row);
            used += kRowHeaderSize + row.size();
        }
        ASSERT_EQ(p.FreeSpace(), kPageSize - kSlottedPrefixSize - p.NumSlots() * kSlotSize - used);
    }
}


// ---------------------------------------------------------------
// TableHeap
// ---------------------------------------------------------------

class TableHeapTest : public ::testing::Test {
protected:
    void SetUp() override {
        prefix_ = "table_heap_test_" + std::to_string(::getpid()) + "_" +
                  ::testing::UnitTest::GetInstance()->current_test_info()->name();
        RemoveDatabaseFiles(prefix_);
    }
    void TearDown() override { RemoveDatabaseFiles(prefix_); }

    static DatabaseOptions Options(std::size_t frames = 64) {
        DatabaseOptions o;
        o.pool_frames = frames;
        return o;
    }

    static std::string RowFor(int i) { return "row-" + std::to_string(i) + std::string(i % 50, '.'); }

    // RID -> bytes of every live row.
    static std::map<std::int64_t, std::string> Contents(const TableHeap& heap) {
        std::map<std::int64_t, std::string> out;
        for (const auto& [rid, bytes] : heap.ScanAll()) out[rid.Pack()] = bytes;
        return out;
    }

    // Creates an empty heap in a committed transaction; returns its first page.
    page_id_t CreateHeap() {
        Database db(prefix_, Options());
        Transaction* t = db.Begin();
        TableHeap heap(db.Bpm(), kInvalidPageId, t);
        db.Commit(t);
        return heap.FirstPageId();
    }

    std::string prefix_;
};


TEST_F(TableHeapTest, InsertGetDeleteAcrossManyPages) {
    Database db(prefix_, Options(16));   // small pool: pages are evicted and re-read
    Transaction* t = db.Begin();
    TableHeap heap(db.Bpm(), kInvalidPageId, t);
    std::map<std::int64_t, std::string> expected;
    for (int i = 0; i < 1000; ++i) {
        RID rid = heap.Insert(RowFor(i), t);
        expected[rid.Pack()] = RowFor(i);
    }
    db.Commit(t);
    EXPECT_GT(heap.NumPages(), 10u);
    EXPECT_EQ(Contents(heap), expected);

    Transaction* d = db.Begin();
    int deleted = 0;
    for (auto it = expected.begin(); it != expected.end();) {
        if (deleted++ % 3 == 0) {
            EXPECT_TRUE(heap.Delete(RID::Unpack(it->first), d));
            EXPECT_FALSE(heap.Delete(RID::Unpack(it->first), d));   // already deleted
            EXPECT_EQ(heap.Get(RID::Unpack(it->first)), std::nullopt);
            it = expected.erase(it);
        } else {
            EXPECT_EQ(heap.Get(RID::Unpack(it->first)), it->second);
            ++it;
        }
    }
    db.Commit(d);
    EXPECT_EQ(Contents(heap), expected);
    EXPECT_THROW(heap.Insert(std::string(kMaxRowSize + 1, 'x'), nullptr), std::invalid_argument);
}


// Abort undoes inserts and deletes by RID, even after other committed
// transactions changed the same pages in between (that is why the undo is
// logical: a byte-level undo would wipe their rows).
TEST_F(TableHeapTest, AbortUndoesByRidAroundOtherTransactionsChanges) {
    Database db(prefix_, Options());
    Transaction* setup = db.Begin();
    TableHeap heap(db.Bpm(), kInvalidPageId, setup);
    std::vector<RID> base;
    for (int i = 0; i < 100; ++i) base.push_back(heap.Insert(RowFor(i), setup));
    db.Commit(setup);
    auto before = Contents(heap);

    Transaction* loser = db.Begin();
    std::vector<RID> loser_rows;
    for (int i = 0; i < 100; i += 2) heap.Delete(base[static_cast<std::size_t>(i)], loser);
    for (int i = 100; i < 300; ++i) loser_rows.push_back(heap.Insert(RowFor(i), loser));

    // Meanwhile another transaction adds rows to the same pages and commits.
    Transaction* other = db.Begin();
    std::map<std::int64_t, std::string> others;
    for (int i = 1000; i < 1050; ++i) others[heap.Insert(RowFor(i), other).Pack()] = RowFor(i);
    db.Commit(other);

    db.Abort(loser);
    auto expected = before;
    expected.insert(others.begin(), others.end());
    EXPECT_EQ(Contents(heap), expected);
}


// Space of committed deletes is reused (once the deleter has finished);
// space of a running delete is not, because its rollback needs the row back
// at the same RID.
TEST_F(TableHeapTest, TombstonesAreReclaimedOnlyAfterTheDeleterFinishes) {
    Database db(prefix_, Options());
    Transaction* setup = db.Begin();
    TableHeap heap(db.Bpm(), kInvalidPageId, setup);
    TransactionManager* txns = db.Txns();
    heap.SetFinishedCheck([txns](txn_id_t id) { return !txns->IsActive(id); });
    std::vector<RID> rids;
    for (int i = 0; i < 300; ++i) rids.push_back(heap.Insert(std::string(100, 'a'), setup));
    db.Commit(setup);
    std::size_t pages = heap.NumPages();

    // Delete everything but keep the deleter running: new rows need new pages.
    Transaction* deleter = db.Begin();
    for (RID r : rids) heap.Delete(r, deleter);
    Transaction* writer = db.Begin();
    std::vector<RID> new_rows;
    for (int i = 0; i < 100; ++i) new_rows.push_back(heap.Insert(std::string(100, 'b'), writer));
    EXPECT_GT(heap.NumPages(), pages);
    db.Commit(writer);
    pages = heap.NumPages();

    // After the deleter commits, the space in the last page can be reused.
    db.Commit(deleter);
    Transaction* w2 = db.Begin();
    for (int i = 0; i < 30; ++i) heap.Insert(std::string(100, 'c'), w2);
    db.Commit(w2);
    EXPECT_EQ(heap.NumPages(), pages);   // fitted into reclaimed space, no new page
    EXPECT_EQ(heap.ScanAll().size(), 130u);
}


// kill -9 with a committed and an unfinished transaction: the committed
// rows survive, the loser's inserts and deletes are rolled back.
TEST_F(TableHeapTest, CrashRecoveryKeepsCommittedAndRollsBackTheLoser) {
    page_id_t first = CreateHeap();
    ASSERT_TRUE(RunInChildAndCrash(prefix_, Options(16), [&](Database& db) {
        TableHeap heap(db.Bpm(), first);
        Transaction* t = db.Begin();
        for (int i = 0; i < 400; ++i) heap.Insert(RowFor(i), t);
        db.Commit(t);
        Transaction* loser = db.Begin();
        for (const auto& [rid, bytes] : heap.ScanAll()) {
            if (rid.slot % 2 == 0) heap.Delete(rid, loser);
        }
        for (int i = 400; i < 700; ++i) heap.Insert(RowFor(i), loser);
        db.Log()->FlushAll();   // the loser's records reach the log: recovery must undo them
    }));

    Database db(prefix_, Options(16));
    EXPECT_EQ(db.LastRecovery().losers, 1u);
    TableHeap heap(db.Bpm(), first);
    std::multiset<std::string> rows;
    for (const auto& [rid, bytes] : heap.ScanAll()) rows.insert(bytes);
    std::multiset<std::string> expected;
    for (int i = 0; i < 400; ++i) expected.insert(RowFor(i));
    EXPECT_EQ(rows, expected);
}


// The kill comes inside an insert that appends a page: the old last page's
// "next" pointer is in the log, the OP_END is not. Recovery undoes that
// page write physically; the chain must end where it ended before.
TEST_F(TableHeapTest, CrashInsideAPageAppendIsUndonePhysically) {
    page_id_t first = CreateHeap();
    DatabaseOptions o = Options(16);
    int writes_in_op = 0;
    bool armed = false;
    o.append_observer = [&](LogManager& log, const LogRecord& r) {
        if (r.type == LogRecordType::kOpEnd) writes_in_op = 0;
        if (r.type == LogRecordType::kPageWrite && ++writes_in_op == 2 && armed) {
            FlushLogAndDie(&log);   // two page writes in one insert = a page append
        }
    };
    ASSERT_TRUE(RunInChildAndCrash(prefix_, o, [&](Database& db) {
        TableHeap heap(db.Bpm(), first);
        Transaction* t = db.Begin();
        for (int i = 0; i < 30; ++i) heap.Insert(std::string(100, 'k'), t);   // fits in one page
        db.Commit(t);
        Transaction* loser = db.Begin();
        armed = true;
        for (int i = 0; i < 100; ++i) heap.Insert(std::string(100, 'l'), loser);
    }));

    Database db(prefix_, Options(16));
    EXPECT_GE(db.LastRecovery().undo_physical, 1u);
    TableHeap heap(db.Bpm(), first);
    EXPECT_EQ(heap.NumPages(), 1u);
    auto rows = heap.ScanAll();
    EXPECT_EQ(rows.size(), 30u);
    for (const auto& [rid, bytes] : rows) EXPECT_EQ(bytes, std::string(100, 'k'));
}

}  // namespace
}  // namespace minidb
