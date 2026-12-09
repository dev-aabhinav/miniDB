#pragma once

#include <memory>
#include <utility>

#include "minidb/buffer_pool_manager.h"
#include "minidb/config.h"
#include "minidb/page.h"
#include "minidb/transaction.h"

namespace minidb {

// How a guard holds its page's latch (see Page in page.h).
enum class LatchMode {
    kNone,    // pinned only: M1-style single-threaded use (tests, tools, recovery)
    kRead,    // shared latch: many readers at once
    kWrite,   // exclusive latch: one writer, no readers
};


// RAII wrapper for one pinned (and possibly latched) page: when the guard
// goes out of scope (normal return, early return or exception) it logs any
// declared change, releases the latch, then unpins. Always in that order:
// the bytes must be final (and logged) before other threads may latch the
// page, and the page must stay pinned while latched.
//
// Move-only: a copy would release the same latch and pin twice.
//
// Writing a page: call BeginWrite(txn) BEFORE changing any byte.
//   - Without a log manager, BeginWrite just means "this page will be dirty".
//   - With a log manager, it snapshots the page. When the change is logged
//     (LogPending() or release), the bytes that changed are compared with the
//     snapshot and appended as ONE kPageWrite record, and its LSN is stored in
//     the page header. So index code stays unaware of the log format: it
//     declares its intent, edits the structs, and the guard logs.
class PageGuard {
public:
    PageGuard() = default;

    PageGuard(BufferPoolManager* bpm, Page* page, LatchMode mode = LatchMode::kNone)
        : bpm_(bpm), page_(page), mode_(mode) {}

    ~PageGuard() { Release(); }


    PageGuard(const PageGuard&) = delete;
    PageGuard& operator=(const PageGuard&) = delete;

    // Move: take over the other guard's page; the other guard becomes empty.
    PageGuard(PageGuard&& other) noexcept
        : bpm_(other.bpm_),
          page_(other.page_),
          mode_(other.mode_),
          dirty_(other.dirty_),
          writing_(other.writing_),
          txn_(other.txn_),
          snapshot_(std::move(other.snapshot_)) {
        other.page_ = nullptr;
        other.writing_ = false;
    }

    PageGuard& operator=(PageGuard&& other) noexcept {
        if (this != &other) {
            // Release the page we held only AFTER taking the new one: in
            // `guard = FetchPageRead(bpm, child)` the right side (latch the
            // child) runs first, then this releases the parent. That order is
            // latch crabbing.
            Release();

            bpm_ = other.bpm_;
            page_ = other.page_;
            mode_ = other.mode_;
            dirty_ = other.dirty_;
            writing_ = other.writing_;
            txn_ = other.txn_;
            snapshot_ = std::move(other.snapshot_);

            other.page_ = nullptr;
            other.writing_ = false;
        }
        return *this;
    }


    // Log (if writing), unlatch, unpin. Safe to call twice.
    //
    // If logging fails (the log file cannot be written), an exception escapes
    // a noexcept destructor and the process terminates. That is deliberate:
    // an engine that cannot write its log cannot keep its durability
    // promise, so stopping is the safe outcome (Postgres does the same: a WAL
    // write failure is a PANIC).
    void Release();

    // "I am about to modify this page as part of transaction txn."
    // Must be called before the first byte changes, on a guard holding the
    // write latch (or no latch, single-threaded). Idempotent.
    // With a log manager, txn must not be null (throws std::logic_error).
    void BeginWrite(Transaction* txn);

    // Logs the changes made since BeginWrite (or since the last LogPending)
    // NOW, while keeping the latch, and takes a new snapshot. Used at the end
    // of an index operation: all its page records must be in the log, and its
    // OP_END after them, before any of its latches is released.
    void LogPending();

    // Puts the page bytes back to the snapshot (undoing unlogged in-memory
    // changes). Used when an operation fails half-way (e.g. the buffer pool
    // is full during a split): its pages are restored before their latches
    // are released, so other threads never see a half-done operation.
    // Only possible with a log manager (no snapshot otherwise).
    void RestoreSnapshot();

    // M1 API, kept for code that does not log (the hash table, tests).
    // Under a log manager this throws std::logic_error: a change made without
    // BeginWrite could not be logged, and recovery would silently lose it.
    void MarkDirty();


    bool IsValid() const { return page_ != nullptr; }
    LatchMode Mode() const { return mode_; }

    page_id_t PageId() const { return page_->GetPageId(); }

    char* Data() { return page_->GetData(); }
    const char* Data() const { return page_->GetData(); }

    // View the page bytes as a node struct, e.g. guard.As<LeafNode>().
    // Safe in practice because: (1) node structs are standard-layout and
    // trivially copyable (static_asserts in the *_page.h files), (2) each frame
    // starts at a multiple of 4096 inside a heap slab that operator new aligns
    // to at least 16 bytes, so 8-byte fields are aligned. (Strictly, the C++
    // standard would want std::memcpy or std::launder here; every major
    // compiler supports this pattern and real engines use it.)
    template <typename T>
    T* As() {
        return reinterpret_cast<T*>(page_->GetData());
    }

    template <typename T>
    const T* As() const {
        return reinterpret_cast<const T*>(page_->GetData());
    }

private:
    // Appends the kPageWrite record for the bytes that changed since the
    // snapshot and stamps its LSN into the page. Returns false if nothing changed.
    bool LogChanges();

    BufferPoolManager* bpm_ = nullptr;
    Page* page_ = nullptr;
    LatchMode mode_ = LatchMode::kNone;
    bool dirty_ = false;

    bool writing_ = false;                 // BeginWrite was called
    Transaction* txn_ = nullptr;           // whose change this is
    std::unique_ptr<char[]> snapshot_;     // page bytes at BeginWrite (only with a log manager)
};


// ---- Factories: pin (and latch) a page and wrap it in a guard ----

// Pinned, NOT latched: single-threaded code only (tests, tools, recovery).
inline PageGuard FetchPageGuard(BufferPoolManager* bpm, page_id_t page_id) {
    return PageGuard(bpm, bpm->FetchPage(page_id));
}

inline PageGuard NewPageGuard(BufferPoolManager* bpm, page_id_t* page_id) {
    return PageGuard(bpm, bpm->NewPage(page_id));
}

// Pinned and latched in shared (read) mode. Blocks while a writer holds it.
inline PageGuard FetchPageRead(BufferPoolManager* bpm, page_id_t page_id) {
    Page* page = bpm->FetchPage(page_id);
    page->RLatch();   // after the pool's mutex is released: never wait for a latch under it
    return PageGuard(bpm, page, LatchMode::kRead);
}

// Pinned and latched in exclusive (write) mode. Blocks while anyone else holds it.
inline PageGuard FetchPageWrite(BufferPoolManager* bpm, page_id_t page_id) {
    Page* page = bpm->FetchPage(page_id);
    page->WLatch();
    return PageGuard(bpm, page, LatchMode::kWrite);
}

// A brand-new page, latched in write mode (nobody can reach it yet, but the
// latch keeps the rules uniform: every page being written is write-latched).
inline PageGuard NewPageWrite(BufferPoolManager* bpm, page_id_t* page_id) {
    Page* page = bpm->NewPage(page_id);
    page->WLatch();
    return PageGuard(bpm, page, LatchMode::kWrite);
}

// Like FetchPageRead, but gives up instead of waiting: returns an empty guard
// if a writer holds the latch. Used by scans moving left-to-right, which must
// never wait for a latch while holding one (writers may latch right-to-left).
inline PageGuard TryFetchPageRead(BufferPoolManager* bpm, page_id_t page_id) {
    Page* page = bpm->FetchPage(page_id);
    if (!page->TryRLatch()) {
        bpm->UnpinPage(page_id, false);
        return PageGuard();
    }
    return PageGuard(bpm, page, LatchMode::kRead);
}

}  // namespace minidb
