#include "minidb/page_guard.h"

#include <cstring>
#include <stdexcept>

#include "minidb/log_record.h"
#include "minidb/page_header.h"

namespace minidb {

void PageGuard::BeginWrite(Transaction* txn) {
    if (writing_) {
        return;   // already declared: keep the ORIGINAL snapshot
    }
    if (mode_ == LatchMode::kRead) {
        throw std::logic_error("PageGuard::BeginWrite on a page latched for reading");
    }

    LogManager* log = bpm_->GetLogManager();
    if (log != nullptr) {
        if (txn == nullptr) {
            throw std::logic_error("PageGuard::BeginWrite: a logged write needs a transaction");
        }
        snapshot_ = std::make_unique<char[]>(kPageSize);
        std::memcpy(snapshot_.get(), page_->GetData(), kPageSize);
    }

    writing_ = true;
    txn_ = txn;
}


void PageGuard::LogPending() {
    if (page_ != nullptr && writing_ && snapshot_ != nullptr && LogChanges()) {
        dirty_ = true;
        // New baseline: later changes (if any) will be logged as a new record.
        std::memcpy(snapshot_.get(), page_->GetData(), kPageSize);
    }
}


void PageGuard::RestoreSnapshot() {
    if (page_ != nullptr && writing_ && snapshot_ != nullptr) {
        std::memcpy(page_->GetData(), snapshot_.get(), kPageSize);
    }
}


void PageGuard::MarkDirty() {
    if (bpm_->GetLogManager() != nullptr && !writing_) {
        throw std::logic_error("page modified without BeginWrite while write-ahead logging is on");
    }
    dirty_ = true;
}


bool PageGuard::LogChanges() {
    const char* now = page_->GetData();
    const char* old = snapshot_.get();

    // Smallest range [first, last] that contains every changed byte.
    // The page header (page LSN) is skipped: we are about to overwrite it.
    std::size_t first = kPageHeaderSize;
    while (first < kPageSize && now[first] == old[first]) {
        ++first;
    }
    if (first == kPageSize) {
        return false;   // nothing changed: no record, page not dirtied
    }
    std::size_t last = kPageSize - 1;
    while (now[last] == old[last]) {
        --last;
    }

    LogRecord record;
    record.type = LogRecordType::kPageWrite;
    record.page_id = page_->GetPageId();
    record.offset = static_cast<std::uint16_t>(first);
    record.before.assign(old + first, old + last + 1);
    record.after.assign(now + first, now + last + 1);

    lsn_t lsn = bpm_->GetLogManager()->Append(record, txn_);

    // The page now contains the change described by `lsn`.
    SetPageLsn(page_->GetData(), lsn);
    return true;
}


void PageGuard::Release() {
    if (page_ == nullptr) {
        return;
    }

    // 1. Log, while still latched: once the latch is released other threads
    //    may change the page, and our record must describe OUR change only.
    if (writing_) {
        if (snapshot_ != nullptr) {
            // Logged write: dirty only if something really changed.
            if (LogChanges()) {
                dirty_ = true;
            }
        } else {
            // Unlogged write (no log manager): BeginWrite means "dirty".
            dirty_ = true;
        }
    }

    // 2. Unlatch, 3. unpin (a latched page must always be pinned).
    if (mode_ == LatchMode::kRead) {
        page_->RUnlatch();
    } else if (mode_ == LatchMode::kWrite) {
        page_->WUnlatch();
    }
    bpm_->UnpinPage(page_->GetPageId(), dirty_);

    page_ = nullptr;
    mode_ = LatchMode::kNone;
    dirty_ = false;
    writing_ = false;
    txn_ = nullptr;
    snapshot_.reset();
}

}  // namespace minidb
