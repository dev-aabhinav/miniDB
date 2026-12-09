#include "minidb/table_heap.h"

#include <mutex>
#include <shared_mutex>
#include <stdexcept>

#include "minidb/log_manager.h"
#include "minidb/page_guard.h"
#include "minidb/slotted_page.h"

namespace minidb {

namespace {

bool IsHeapPage(const char* data) {
    return reinterpret_cast<const SlottedHeader*>(data + kPageHeaderSize)->page_type == kHeapPageType;
}

}  // namespace


TableHeap::TableHeap(BufferPoolManager* bpm, page_id_t first_page, Transaction* txn)
    : bpm_(bpm), first_page_(first_page), last_page_hint_(first_page) {
    if (first_page_ == kInvalidPageId) {
        std::shared_lock<std::shared_mutex> no_checkpoint(bpm_->CheckpointLatch());
        PageGuard page = NewPageWrite(bpm_, &first_page_);
        page.BeginWrite(txn);
        SlottedPage(page.Data()).Init();
        last_page_hint_ = first_page_;
        // Creating the first page is not undone on rollback: an empty heap
        // page nobody points to is harmless (the catalog row that would point
        // to it is undone instead).
    }
}


void TableHeap::LogOperationEnd(Transaction* txn, OpKind op, RID rid, lsn_t undo_next) const {
    LogManager* log = bpm_->GetLogManager();
    if (log == nullptr || txn == nullptr) {
        return;
    }
    LogRecord record;
    record.type = LogRecordType::kOpEnd;
    record.op = op;
    record.op_page = rid.page_id;
    record.value = rid.slot;
    record.undo_next = undo_next;
    log->Append(record, txn);
}


RID TableHeap::Insert(std::string_view row, Transaction* txn) {
    if (row.size() > kMaxRowSize) {
        throw std::invalid_argument("row of " + std::to_string(row.size()) + " bytes is larger than a page allows (" +
                                    std::to_string(kMaxRowSize) + ")");
    }
    // No checkpoint while this operation is half-done (see BPlusTree::RunWrite).
    std::shared_lock<std::shared_mutex> no_checkpoint(bpm_->CheckpointLatch());
    lsn_t before = (txn != nullptr) ? txn->prev_lsn.load() : kInvalidLsn;

    // Find the real last page: the hint may be behind if another thread
    // appended pages. Write latches, taken left to right like everyone else.
    PageGuard page = FetchPageWrite(bpm_, last_page_hint_.load());
    while (SlottedPage(page.Data()).NextPage() != kInvalidPageId) {
        page = FetchPageWrite(bpm_, SlottedPage(page.Data()).NextPage());   // latch next, then release current
    }

    page.BeginWrite(txn);
    PageGuard fresh;   // a new last page, if needed
    RID rid;
    try {
        SlottedPage sp(page.Data());
        int slot = sp.Insert(row);
        if (slot < 0 && finished_) {
            // Full: space held by committed deletes can be reused now.
            if (sp.ReclaimTombstones(finished_) > 0) {
                slot = sp.Insert(row);
            }
        }
        if (slot >= 0) {
            rid = RID{page.PageId(), static_cast<std::uint16_t>(slot)};
        } else {
            // Append a page to the chain and put the row there.
            page_id_t fresh_id;
            fresh = NewPageWrite(bpm_, &fresh_id);
            fresh.BeginWrite(txn);
            SlottedPage fp(fresh.Data());
            fp.Init();
            slot = fp.Insert(row);   // always fits: an empty page takes any row <= kMaxRowSize
            sp.SetNextPage(fresh_id);
            rid = RID{fresh_id, static_cast<std::uint16_t>(slot)};
        }

        // Page records, then the OP_END, while every changed page is still
        // write-latched (physical undo of an unfinished operation stays safe).
        page.LogPending();
        if (fresh.IsValid()) fresh.LogPending();
        LogOperationEnd(txn, OpKind::kHeapInsert, rid, before);
    } catch (...) {
        page.RestoreSnapshot();
        if (fresh.IsValid()) fresh.RestoreSnapshot();
        throw;
    }

    if (fresh.IsValid()) {
        last_page_hint_ = rid.page_id;
    }
    return rid;
}


bool TableHeap::Delete(RID rid, Transaction* txn) {
    std::shared_lock<std::shared_mutex> no_checkpoint(bpm_->CheckpointLatch());
    lsn_t before = (txn != nullptr) ? txn->prev_lsn.load() : kInvalidLsn;

    PageGuard page = FetchPageWrite(bpm_, rid.page_id);
    if (!IsHeapPage(page.Data())) {
        return false;
    }
    SlottedPage sp(page.Data());
    if (sp.State(rid.slot) != SlottedPage::SlotState::kLive) {
        return false;
    }
    page.BeginWrite(txn);
    if (txn == nullptr) {
        sp.Free(rid.slot);   // no transaction, no rollback: nothing to keep
    } else {
        sp.MarkDeleted(rid.slot, txn->id);
    }
    page.LogPending();
    LogOperationEnd(txn, OpKind::kHeapDelete, rid, before);
    return true;
}


std::optional<std::string> TableHeap::Get(RID rid) const {
    if (!rid.IsValid()) {
        return std::nullopt;
    }
    PageGuard page = FetchPageRead(bpm_, rid.page_id);
    if (!IsHeapPage(page.Data())) {
        return std::nullopt;
    }
    SlottedPage sp(const_cast<char*>(page.Data()));   // only read: the view is not const-aware
    if (sp.State(rid.slot) != SlottedPage::SlotState::kLive) {
        return std::nullopt;
    }
    return std::string(sp.Row(rid.slot));
}


void TableHeap::Scan(const std::function<bool(RID, const std::string&)>& fn) const {
    page_id_t pid = first_page_;
    while (pid != kInvalidPageId) {
        std::vector<std::pair<RID, std::string>> rows;
        {
            // Copy this page's live rows out, then let go of the latch before
            // calling fn. Pages are never removed and `next` only ever changes
            // from "none" to a new page, so reading it here is enough to go on.
            PageGuard page = FetchPageRead(bpm_, pid);
            SlottedPage sp(const_cast<char*>(page.Data()));
            for (std::uint16_t s = 0; s < sp.NumSlots(); ++s) {
                if (sp.State(s) == SlottedPage::SlotState::kLive) {
                    rows.emplace_back(RID{pid, s}, std::string(sp.Row(s)));
                }
            }
            pid = sp.NextPage();
        }
        for (const auto& [rid, bytes] : rows) {
            if (!fn(rid, bytes)) {
                return;
            }
        }
    }
}


std::vector<std::pair<RID, std::string>> TableHeap::ScanAll() const {
    std::vector<std::pair<RID, std::string>> out;
    Scan([&](RID rid, const std::string& bytes) {
        out.emplace_back(rid, bytes);
        return true;
    });
    return out;
}


std::size_t TableHeap::NumPages() const {
    std::size_t n = 0;
    for (page_id_t pid = first_page_; pid != kInvalidPageId; ++n) {
        PageGuard page = FetchPageRead(bpm_, pid);
        pid = SlottedPage(const_cast<char*>(page.Data())).NextPage();
    }
    return n;
}


void TableHeap::UndoOperation(const LogRecord& op_end, Transaction* txn, BufferPoolManager* bpm, LogManager* log) {
    // The inverse is applied BY RID, whatever has happened to the page since
    // (compaction, other rows): that is what makes it logical. Its page
    // change is a normal kPageWrite, closed by a CLR while the latch is held,
    // exactly like the tree's inverse operations (a crash in between undoes
    // the page write physically, then this OP_END again).
    std::shared_lock<std::shared_mutex> no_checkpoint(bpm->CheckpointLatch());
    RID rid{op_end.op_page, static_cast<std::uint16_t>(op_end.value)};
    PageGuard page = FetchPageWrite(bpm, rid.page_id);
    page.BeginWrite(txn);
    SlottedPage sp(page.Data());
    if (op_end.op == OpKind::kHeapInsert) {
        sp.Free(rid.slot);
    } else {
        sp.Unmark(rid.slot);
    }
    page.LogPending();

    LogRecord clr;
    clr.type = LogRecordType::kClr;
    clr.undo_next = op_end.undo_next;
    log->Append(clr, txn);
}

}  // namespace minidb
