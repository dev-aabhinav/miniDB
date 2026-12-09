#include "minidb/events.h"

#include <algorithm>

namespace minidb {

const char* ToString(EventType t) {
    switch (t) {
        case EventType::kEvict: return "evict";
        case EventType::kPageWrite: return "page_write";
        case EventType::kSplit: return "split";
        case EventType::kMerge: return "merge";
        case EventType::kNewRoot: return "new_root";
        case EventType::kRootCollapse: return "root_collapse";
        case EventType::kLogFlush: return "log_flush";
        case EventType::kCheckpoint: return "checkpoint";
        case EventType::kTxnCommit: return "commit";
        case EventType::kTxnAbort: return "abort";
        case EventType::kLockWait: return "lock_wait";
        case EventType::kDeadlock: return "deadlock";
        case EventType::kQuery: return "query";
        case EventType::kCrashLab: return "crash_lab";
        case EventType::kCount: break;
    }
    return "?";
}


void EventLog::Publish(EventType type, std::int64_t a, std::int64_t b, std::string detail) {
    std::int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
    counts_[static_cast<std::size_t>(type)].fetch_add(1);
    std::lock_guard<std::mutex> lock(mu_);
    // The sequence number is taken under the lock, so the ring always holds
    // consecutive numbers: slot = seq % capacity.
    std::uint64_t seq = next_seq_.load();
    Event& e = ring_[seq % kCapacity];
    e.seq = seq;
    e.time_ms = now;
    e.type = type;
    e.a = a;
    e.b = b;
    e.detail = std::move(detail);
    next_seq_.store(seq + 1);
}


std::vector<Event> EventLog::Since(std::uint64_t after, std::size_t max, std::uint64_t* missed) const {
    std::lock_guard<std::mutex> lock(mu_);
    std::uint64_t newest = next_seq_.load() - 1;
    std::uint64_t oldest_kept = newest >= kCapacity ? newest - kCapacity + 1 : 1;
    std::uint64_t from = std::max(after + 1, oldest_kept);
    if (missed != nullptr) *missed = from > after + 1 ? from - (after + 1) : 0;
    std::vector<Event> out;
    for (std::uint64_t s = from; s <= newest && out.size() < max; ++s) {
        out.push_back(ring_[s % kCapacity]);
    }
    return out;
}

}  // namespace minidb
