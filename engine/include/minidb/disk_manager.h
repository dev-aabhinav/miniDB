#pragma once

#include <atomic>
#include <cstdint>
#include <string>

#include "minidb/config.h"

namespace minidb {

// Lowest layer of the engine: reads and writes whole 4KB pages
// to a single data file. It does no caching; that is the buffer pool's job.
//
// Thread-safety (M3): the buffer pool calls it only while holding its own
// mutex, so calls never overlap in practice. The counters are atomics anyway,
// because monitoring code (benchmarks, later the dashboard) reads them from
// other threads. pread/pwrite themselves are safe to call concurrently.
class DiskManager {
public:
    // Opens the file, creating it if it does not exist.
    explicit DiskManager(const std::string& file_path);

    ~DiskManager();

    // Owns a file descriptor, so copying would double-close it.
    DiskManager(const DiskManager&) = delete;
    DiskManager& operator=(const DiskManager&) = delete;


    // Copies page `page_id` from disk into `out` (must hold kPageSize bytes).
    // A page that was allocated but never written reads back as all zeros.
    void ReadPage(page_id_t page_id, char* out);

    // Writes kPageSize bytes from `data` to page `page_id`.
    void WritePage(page_id_t page_id, const char* data);

    // Reserves a new page id at the end of the file and returns it.
    page_id_t AllocatePage();

    // Recovery only: the log mentions page_id, which may lie beyond the end
    // of the file (allocated before the crash but never written). Makes it a
    // valid id; it reads as zeros until written. No-op if it already exists.
    void EnsurePage(page_id_t page_id);

    // Forces written pages to stable storage (fsync).
    void Sync();

    // Benchmarks only: fsync, then ask the kernel to drop this file's pages
    // from the OS page cache, so the next reads really go to the device.
    // Advisory: returns false if the kernel refused.
    bool DropOsCache();


    page_id_t NumPages() const { return num_pages_.load(); }

    // I/O counters, used later by benchmarks to prove "cold" runs hit disk.
    std::uint64_t NumReads() const { return num_reads_.load(); }
    std::uint64_t NumWrites() const { return num_writes_.load(); }

private:
    void CheckPageId(page_id_t page_id) const;

    std::string file_path_;
    int fd_ = -1;

    std::atomic<page_id_t> num_pages_{0};

    std::atomic<std::uint64_t> num_reads_{0};
    std::atomic<std::uint64_t> num_writes_{0};
};

}  // namespace minidb
