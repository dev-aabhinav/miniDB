#pragma once

#include <shared_mutex>

#include "minidb/config.h"

namespace minidb {

// Metadata for one buffer-pool frame, plus a pointer to its 4KB of data.
//
// Callers (B+ tree, hash table) read and write the bytes via GetData().
// Only BufferPoolManager may change page_id_, pin_count_ and is_dirty_,
// and only while holding its own mutex.
//
// Concurrency (M3): every frame has a reader-writer LATCH protecting the
// page's BYTES. Many threads may hold it in shared mode (reading), or one
// thread in exclusive mode (writing). Rules:
//   - pin first (FetchPage), then latch; unlatch first, then unpin.
//     A latched page is therefore always pinned, so it can never be evicted
//     while someone is reading or writing its bytes.
//   - the buffer pool's own mutex is never held while waiting for a latch.
// Callers normally use PageGuard (page_guard.h), which follows these rules.
class Page {
public:
    char* GetData() { return data_; }
    const char* GetData() const { return data_; }

    page_id_t GetPageId() const { return page_id_; }
    int GetPinCount() const { return pin_count_; }
    bool IsDirty() const { return is_dirty_; }

    void RLatch() { latch_.lock_shared(); }
    void RUnlatch() { latch_.unlock_shared(); }
    bool TryRLatch() { return latch_.try_lock_shared(); }
    void WLatch() { latch_.lock(); }
    void WUnlatch() { latch_.unlock(); }

private:
    friend class BufferPoolManager;

    char* data_ = nullptr;                 // points into the pool's memory slab
    page_id_t page_id_ = kInvalidPageId;   // which disk page is in this frame
    int pin_count_ = 0;                    // how many users are using it now
    bool is_dirty_ = false;                // modified since read from disk?

    // std::shared_mutex cannot be copied or moved, so neither can Page.
    // That is fine: pages live in a vector created once with its final size.
    std::shared_mutex latch_;
};

}  // namespace minidb
