#include "minidb_server/checkpointer.h"

#include <cstdio>

namespace minidb {
namespace server {

Checkpointer::Checkpointer(Database* db, std::uint64_t log_bytes, std::chrono::milliseconds interval)
    : db_(db), log_bytes_(log_bytes), interval_(interval), thread_([this] { Loop(); }) {}


Checkpointer::~Checkpointer() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        stop_ = true;   // under the mutex: no lost wake-up (see VisitorManager)
    }
    cv_.notify_all();
    thread_.join();
}


void Checkpointer::Loop() {
    // Bytes appended since the last checkpoint taken here. BytesAppended()
    // counts every record ever appended by this process, so the difference
    // works across truncations (LSNs would too, but this says what we mean).
    std::uint64_t at_last = db_->Log()->BytesAppended();
    std::unique_lock<std::mutex> lock(mu_);
    while (!cv_.wait_for(lock, interval_, [this] { return stop_; })) {
        if (db_->Log()->BytesAppended() - at_last < log_bytes_) continue;
        lock.unlock();
        try {
            db_->Checkpoint();
            checkpoints_.fetch_add(1);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "miniDB: checkpoint failed: %s\n", e.what());
        }
        at_last = db_->Log()->BytesAppended();
        lock.lock();
    }
}

}  // namespace server
}  // namespace minidb
