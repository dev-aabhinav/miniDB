#pragma once

#include <memory>
#include <utility>

#include "minidb/buffer_pool_manager.h"
#include "minidb/config.h"
#include "minidb/page.h"
#include "minidb/transaction.h"

namespace minidb {

// RAII wrapper for one pinned page: unpins it automatically when the guard
// goes out of scope (normal return, early return or exception).
//
// Move-only: a copy would unpin the same page twice.
//
// Writing a page (M2): call BeginWrite(txn) BEFORE changing any byte.
//   - Without a log manager, BeginWrite just means "this page will be dirty".
//   - With a log manager, it snapshots the page. When the guard is released,
//     the bytes that changed are compared with the snapshot and appended to
//     the log as ONE kPageWrite record (before and after images of the
//     smallest byte range covering every change), and that record's LSN is
//     stored in the page header. So index code stays unaware of the log
//     format: it declares its intent, edits the structs, and the guard logs.
class PageGuard {
public:
    PageGuard() = default;

    PageGuard(BufferPoolManager* bpm, Page* page) : bpm_(bpm), page_(page) {}

    ~PageGuard() { Release(); }


    PageGuard(const PageGuard&) = delete;
    PageGuard& operator=(const PageGuard&) = delete;

    // Move: take over the other guard's page; the other guard becomes empty.
    PageGuard(PageGuard&& other) noexcept
        : bpm_(other.bpm_),
          page_(other.page_),
          dirty_(other.dirty_),
          writing_(other.writing_),
          txn_(other.txn_),
          snapshot_(std::move(other.snapshot_)) {
        other.page_ = nullptr;
        other.writing_ = false;
    }

    PageGuard& operator=(PageGuard&& other) noexcept {
        if (this != &other) {
            Release();  // unpin (and log) the page we held before taking the new one

            bpm_ = other.bpm_;
            page_ = other.page_;
            dirty_ = other.dirty_;
            writing_ = other.writing_;
            txn_ = other.txn_;
            snapshot_ = std::move(other.snapshot_);

            other.page_ = nullptr;
            other.writing_ = false;
        }
        return *this;
    }


    // Unpin now instead of waiting for the destructor. Safe to call twice.
    //
    // If the page was being written under a log manager, this is where its
    // log record is appended. If that append fails (the log file cannot be
    // written), an exception escapes a noexcept destructor and the process
    // terminates. That is deliberate: an engine that cannot write its log
    // cannot keep its durability promise, so stopping is the safe outcome
    // (Postgres does the same: a WAL write failure is a PANIC).
    void Release();

    // "I am about to modify this page as part of transaction txn."
    // Must be called before the first byte changes. Idempotent.
    // With a log manager, txn must not be null (throws std::logic_error).
    void BeginWrite(Transaction* txn);

    // M1 API, kept for code that does not log (the hash table, tests).
    // Under a log manager this throws std::logic_error: a change made without
    // BeginWrite could not be logged, and recovery would silently lose it.
    void MarkDirty();


    bool IsValid() const { return page_ != nullptr; }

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
    // Appends the kPageWrite record for the bytes that changed since
    // BeginWrite and stamps its LSN into the page. Returns false if nothing changed.
    bool LogChanges();

    BufferPoolManager* bpm_ = nullptr;
    Page* page_ = nullptr;
    bool dirty_ = false;

    bool writing_ = false;                 // BeginWrite was called
    Transaction* txn_ = nullptr;           // whose change this is
    std::unique_ptr<char[]> snapshot_;     // page bytes at BeginWrite (only with a log manager)
};


// Convenience: fetch / create a page and wrap it in a guard straight away.
inline PageGuard FetchPageGuard(BufferPoolManager* bpm, page_id_t page_id) {
    return PageGuard(bpm, bpm->FetchPage(page_id));
}

inline PageGuard NewPageGuard(BufferPoolManager* bpm, page_id_t* page_id) {
    return PageGuard(bpm, bpm->NewPage(page_id));
}

}  // namespace minidb
