#pragma once

#include <cstdint>
#include <atomic>
#include <optional>
#include <shared_mutex>
#include <stdexcept>
#include <vector>

#include "minidb/buffer_pool_manager.h"
#include "minidb/config.h"
#include "minidb/hash_table_page.h"

namespace minidb {

// Thrown when a bucket would need to split beyond kMaxGlobalDepth.
class HashTableFullError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};


struct HashTableStats {
    int global_depth = 0;
    std::int64_t directory_size = 0;     // 2^global_depth entries
    std::int64_t num_buckets = 0;        // distinct bucket pages
    std::int64_t num_keys = 0;
    std::int64_t directory_pages = 0;
    double avg_bucket_fill = 0.0;        // num_keys / (num_buckets * bucket_max_size)
    std::vector<std::int64_t> buckets_by_local_depth;   // index = local depth
};


// Disk-backed extendible hash table: int64 key -> int64 value, unique keys.
//
//   meta page       : global depth + ids of the directory pages
//   directory pages : 2^global_depth bucket page ids, 1024 per page
//   bucket pages    : up to bucket_max_size unsorted key/value pairs
//
// Lookup = hash, take the low global_depth bits, read 1 directory page and
// 1 bucket page. The meta page is cached in memory and written on change.
//
// Splits buckets and doubles the directory; never merges or shrinks.
//
// Thread-safe (M3), with two levels of latching:
//   - dir_latch_ (a std::shared_mutex in memory) protects the directory's
//     SHAPE: global depth, directory pages, which entry points to which bucket.
//     Find / Insert / Remove hold it SHARED, so they run in parallel;
//     a bucket split or directory doubling holds it EXCLUSIVE.
//   - each bucket page's own latch protects its contents: read latch for
//     Find, write latch for Insert / Remove.
// An Insert into a full bucket releases everything, takes dir_latch_
// exclusively, checks the bucket is STILL full (another thread may have
// split it meanwhile), splits it, and retries. Splits are rare (one per ~255
// inserts), so most operations never wait for the exclusive latch.
class ExtendibleHashTable {
public:
    // meta_page_id == kInvalidPageId: create a new table with one bucket.
    // Otherwise open an existing one (its stored bucket size is used).
    // The SAME hash function must be used every time a table is opened.
    explicit ExtendibleHashTable(BufferPoolManager* bpm,
                                 page_id_t meta_page_id = kInvalidPageId,
                                 int bucket_max_size = kBucketCapacity,
                                 HashFunction hash = HashKey);


    std::optional<ValueType> Find(KeyType key) const;

    // false if the key already exists. Splits / doubles as needed.
    // Throws HashTableFullError past kMaxGlobalDepth.
    bool Insert(KeyType key, ValueType value);

    // false if the key was not there. Buckets never merge.
    bool Remove(KeyType key);


    int GlobalDepth() const {
        std::shared_lock<std::shared_mutex> lock(dir_latch_);
        return global_depth_;
    }
    std::int64_t DirectorySize() const { return std::int64_t{1} << GlobalDepth(); }
    page_id_t MetaPageId() const { return meta_page_id_; }

    // Walks every bucket. For tests and reports only.
    HashTableStats Stats() const;

    // Counters for the growth experiment (bench/hash_growth.cpp).
    std::int64_t NumSplits() const { return num_splits_.load(); }
    std::int64_t NumDoublings() const { return num_doublings_.load(); }

    // Bucket page id that directory entry `index` points to (tests).
    page_id_t BucketAt(std::int64_t index) const;

private:
    // The *Locked helpers require dir_latch_ to be held (shared or exclusive).
    // A std::shared_mutex cannot be locked twice by the same thread, so
    // internal code calls these instead of the public, self-locking versions.
    page_id_t BucketAtLocked(std::int64_t index) const;
    std::int64_t DirectorySizeLocked() const { return std::int64_t{1} << global_depth_; }

    // Directory index for a key: its low global_depth hash bits.
    std::int64_t DirIndex(KeyType key) const;

    void SetBucketAt(std::int64_t index, page_id_t bucket);

    // Doubles the directory: entries [0, 2^g) are copied to [2^g, 2^(g+1)).
    // Requires dir_latch_ exclusive.
    void DoubleDirectory();

    // Splits the bucket that directory entry `index` points to.
    // Requires dir_latch_ exclusive.
    void SplitBucket(std::int64_t index);

    // Requires dir_latch_ exclusive (or no other thread, in the constructor).
    void SaveMeta();

    BufferPoolManager* bpm_;
    page_id_t meta_page_id_;
    HashFunction hash_;

    int bucket_max_size_;

    mutable std::shared_mutex dir_latch_;
    int global_depth_ = 0;                   // guarded by dir_latch_
    std::vector<page_id_t> dir_pages_;       // guarded by dir_latch_ (cached copy of the meta page)

    std::atomic<std::int64_t> num_splits_{0};
    std::atomic<std::int64_t> num_doublings_{0};
};

}  // namespace minidb
