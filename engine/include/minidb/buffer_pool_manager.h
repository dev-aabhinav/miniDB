#pragma once

#include <cstddef>
#include <cstdint>
#include <atomic>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <unordered_map>
#include <vector>

#include "minidb/config.h"
#include "minidb/events.h"
#include "minidb/disk_manager.h"
#include "minidb/log_manager.h"
#include "minidb/replacer.h"
#include "minidb/page.h"

namespace minidb {

// Thrown when a page must be brought into memory but every frame is pinned.
// We fail fast instead of waiting. (With several threads, waiting for an
// unpin would be possible, but a thread that holds pins while waiting could
// deadlock with another doing the same; failing fast keeps it simple.)
class BufferPoolFullError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};


// Which replacement policy the pool uses (see replacer.h).
enum class ReplacementPolicy {
    kLRU,    // classic LRU, ordered by unpin time
    kLRU2,   // LRU-K with K = 2: resists sequential flooding
};


// Caches disk pages in a fixed number of in-memory frames.
//
//   page_table_ : page id -> frame id, for pages currently in memory
//   free_list_  : frames never used yet (always used before evicting)
//   replacer_   : unpinned frames, ordered by the chosen policy (eviction candidates)
//
// Every FetchPage / NewPage must be matched by exactly one UnpinPage.
//
// Thread-safe (M3): one mutex (latch_) protects the page table, free list,
// replacer and every frame's metadata (page id, pin count, dirty flag). It is
// held for the whole of FetchPage/NewPage, INCLUDING the disk read of a miss
// and the write-back of a dirty victim. Simple and obviously correct; the
// price is that every page access in every thread goes through this one
// mutex, and a miss blocks everyone (see bench/results for how it scales).
// The bytes of a page are protected by the page's own latch, not this mutex.
class BufferPoolManager {
public:
    // log_manager == nullptr: no write-ahead logging (the M1 behaviour, still
    // used by the index tests and the hash table). Otherwise every page
    // change must be logged through PageGuard::BeginWrite, and the WAL rule
    // is enforced before any dirty page is written.
    BufferPoolManager(std::size_t pool_size, DiskManager* disk_manager,
                      ReplacementPolicy policy = ReplacementPolicy::kLRU,
                      LogManager* log_manager = nullptr);

    // Writes back all dirty pages.
    ~BufferPoolManager();

    BufferPoolManager(const BufferPoolManager&) = delete;
    BufferPoolManager& operator=(const BufferPoolManager&) = delete;


    // Returns the page pinned (pin count + 1). Reads it from disk on a miss.
    // Throws BufferPoolFullError if it is not in memory and all frames are pinned.
    Page* FetchPage(page_id_t page_id);

    // Allocates a brand-new zeroed page, pinned, and stores its id in *page_id.
    // Throws BufferPoolFullError if all frames are pinned.
    Page* NewPage(page_id_t* page_id);

    // Caller is done with the page. is_dirty = "I modified it".
    // Returns false if the page is not in memory or was not pinned.
    bool UnpinPage(page_id_t page_id, bool is_dirty);

    // Writes the page to disk (if in memory) and marks it clean.
    // Precondition: no thread is modifying this page right now (it reads the
    // bytes without the page latch). Database::Checkpoint guarantees that.
    bool FlushPage(page_id_t page_id);

    // Writes every dirty page in memory to disk. Same precondition, for all
    // pages: call it only while no write operation is running.
    void FlushAllPages();

    // Drops the page from memory and frees its frame.
    // Returns false if the page is pinned (someone is still using it).
    // Note: the disk page id is not reused (DiskManager has no free list).
    bool DeletePage(page_id_t page_id);


    std::size_t PoolSize() const { return pages_.size(); }

    LogManager* GetLogManager() const { return log_manager_; }
    DiskManager* GetDiskManager() const { return disk_manager_; }

    // Number of times writing a dirty page first had to force the log to
    // disk (the WAL rule in action). Shown on the dashboard later.
    std::uint64_t WalForcedFlushes() const { return wal_forced_flushes_.load(); }

    // Write operations (index Insert/Remove, rollback steps) hold this in
    // SHARED mode for their whole duration; Database::Checkpoint holds it in
    // EXCLUSIVE mode. A sharp checkpoint flushes "everything so far", which is
    // only meaningful if no operation is half-done while it runs.
    std::shared_mutex& CheckpointLatch() { return checkpoint_latch_; }

    // Hit/miss counters, used later to measure buffer-pool hit rate.
    std::uint64_t Hits() const { return hits_.load(); }
    std::uint64_t Misses() const { return misses_.load(); }
    std::uint64_t Evictions() const { return evictions_.load(); }
    std::uint64_t PagesWritten() const { return pages_written_.load(); }

    // Dashboard (M7): where evictions, write-backs and tree changes are
    // published. nullptr (the default) = no events.
    void SetEventLog(EventLog* events) { events_ = events; }
    EventLog* Events() const { return events_; }

    // One frame's state, for the dashboard's buffer pool view.
    struct FrameInfo {
        frame_id_t frame;
        page_id_t page_id;   // kInvalidPageId: empty frame
        int pin_count;
        bool dirty;
        std::int32_t page_type;   // first 4 bytes after the page LSN (tree node / heap page type),
                                  // or kPageTypeBusy if the page was latched for writing
    };
    static constexpr std::int32_t kPageTypeBusy = -1;
    std::vector<FrameInfo> Snapshot();

private:
    // Returns a frame to load a new page into: from the free list,
    // otherwise an evicted victim (written back first if dirty).
    // Caller holds latch_.
    frame_id_t GetFreeFrame();

    // THE WAL RULE: the log must be durable up to the page's LSN before
    // the page itself may be written to the data file.
    void WriteBack(const Page& page);

    DiskManager* disk_manager_;
    LogManager* log_manager_;

    std::mutex latch_;           // protects everything below except the atomics
    std::shared_mutex checkpoint_latch_;

    std::vector<char> memory_;   // pool_size * kPageSize bytes, one slab
    std::vector<Page> pages_;    // metadata, pages_[f] describes frame f

    std::unordered_map<page_id_t, frame_id_t> page_table_;
    std::vector<frame_id_t> free_list_;
    std::unique_ptr<Replacer> replacer_;

    // Atomics: written under latch_, but read by monitoring code without it.
    std::atomic<std::uint64_t> hits_{0};
    std::atomic<std::uint64_t> misses_{0};
    std::atomic<std::uint64_t> wal_forced_flushes_{0};
    std::atomic<std::uint64_t> evictions_{0};
    std::atomic<std::uint64_t> pages_written_{0};
    EventLog* events_ = nullptr;
};

}  // namespace minidb
