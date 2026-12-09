#pragma once

// Periodic checkpoints for a long-running server (M9).
//
// The log is truncated only at a checkpoint taken while no transaction has
// records in it (ADR 0037). The engine checkpoints when it opens and closes;
// a server runs for weeks, so without this its log would grow until the next
// restart. Every `interval` this thread looks at how much log was written since
// the last checkpoint, and takes one when it is more than `log_bytes`. A
// checkpoint holds writers off while it flushes dirty pages (at most the
// buffer pool: 4 MB), so it is not taken more often than needed.

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

#include "minidb/database.h"

namespace minidb {
namespace server {

class Checkpointer {
public:
    Checkpointer(Database* db, std::uint64_t log_bytes = 8 << 20,
                 std::chrono::milliseconds interval = std::chrono::seconds(2));
    ~Checkpointer();

    Checkpointer(const Checkpointer&) = delete;
    Checkpointer& operator=(const Checkpointer&) = delete;

    std::uint64_t Checkpoints() const { return checkpoints_.load(); }

private:
    void Loop();

    Database* db_;
    std::uint64_t log_bytes_;
    std::chrono::milliseconds interval_;
    std::atomic<std::uint64_t> checkpoints_{0};
    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::thread thread_;
};

}  // namespace server
}  // namespace minidb
