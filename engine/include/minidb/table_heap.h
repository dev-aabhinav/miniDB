#pragma once

// Table heap (M5): a table's rows, unordered, in a chain of slotted pages.
//
//   first page -> page -> page -> ... -> last page (new rows go here)
//
// A row is addressed by its RID (page, slot) for its whole life. Indexes map
// key -> RID; a full table scan walks the chain.
//
// Logging and rollback follow the B+ tree's pattern (ADR 0017): each Insert
// or Delete changes its page(s) under write latches, logs the page changes
// (kPageWrite) and then ONE kOpEnd record (kHeapInsert / kHeapDelete, with
// the RID), all before releasing the latches. Rollback of a finished
// operation is LOGICAL, by RID:
//   undo insert = free the slot          undo delete = clear the tombstone
// so it stays correct even if other transactions have since compacted the
// page or added rows to it.
//
// Delete leaves a TOMBSTONE (slotted_page.h): the row's bytes and slot stay
// until the deleting transaction has finished. Only then can an insert reuse
// the space (ReclaimTombstones), because a rolled-back delete must be able
// to bring the row back at the same RID, which indexes still point to.
//
// Concurrency: page latches only. Inserts write-latch the last page; scans
// read-latch one page at a time, copying its rows out. Both move along the
// chain left to right only, so they cannot deadlock. Transactional isolation
// (who may see or change which row) is the caller's job: TableManager's
// locks (M5).
//
// Pages are never removed from the chain, even when empty (a known
// limitation, like Postgres before VACUUM truncation).

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "minidb/buffer_pool_manager.h"
#include "minidb/log_record.h"
#include "minidb/rid.h"
#include "minidb/transaction.h"

namespace minidb {

class LogManager;

class TableHeap {
public:
    // first_page == kInvalidPageId: create a new heap (one empty page),
    // logged as part of `txn`. Otherwise open the heap that starts there.
    explicit TableHeap(BufferPoolManager* bpm, page_id_t first_page = kInvalidPageId, Transaction* txn = nullptr);

    page_id_t FirstPageId() const { return first_page_; }

    // "Has the transaction with this id finished?" Tombstones of finished
    // transactions can be reclaimed. Without it (the default) none are, which
    // is always safe but never reuses deleted rows' space.
    void SetFinishedCheck(std::function<bool(txn_id_t)> finished) { finished_ = std::move(finished); }

    // Stores the row bytes; returns the new RID. Throws std::invalid_argument
    // if the row is larger than kMaxRowSize.
    RID Insert(std::string_view row, Transaction* txn);

    // Turns the live row at `rid` into a tombstone of `txn`. False (nothing
    // changed) if there is no live row there.
    bool Delete(RID rid, Transaction* txn);

    // The bytes of the live row at `rid`, or nullopt (free slot, tombstone,
    // or no such page in this heap).
    std::optional<std::string> Get(RID rid) const;

    // Every live row, page by page in chain order. Each page is read-latched
    // only while its rows are copied out.
    std::vector<std::pair<RID, std::string>> ScanAll() const;

    // Calls fn(rid, bytes) for every live row; stops early if fn returns false.
    // fn runs with NO latch held (it may do anything, including lock waits).
    void Scan(const std::function<bool(RID, const std::string&)>& fn) const;

    std::size_t NumPages() const;

    // Rollback of a finished kHeapInsert / kHeapDelete (called by UndoRecord,
    // during runtime abort and recovery). Writes the page change and the CLR
    // that closes it (undo_next = the OP_END's undo_next) under the latch.
    static void UndoOperation(const LogRecord& op_end, Transaction* txn, BufferPoolManager* bpm, LogManager* log);

private:
    // Appends the OP_END for a finished heap operation.
    void LogOperationEnd(Transaction* txn, OpKind op, RID rid, lsn_t undo_next) const;

    BufferPoolManager* bpm_;
    page_id_t first_page_;
    std::atomic<page_id_t> last_page_hint_;   // where inserts start looking; may lag behind
    std::function<bool(txn_id_t)> finished_;
};

}  // namespace minidb
