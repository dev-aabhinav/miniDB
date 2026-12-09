#pragma once

// Engine events for the live dashboard (M7).
//
// Components publish NOTABLE events here: a page evicted or written back, a
// B+ tree split or merge, a log flush, a checkpoint, a transaction ending,
// a lock wait or deadlock. Very frequent ones (every page hit, every log
// append) are not published one by one; they stay plain counters in their
// components, which the API reads directly.
//
// The log keeps the last kCapacity events in a ring buffer with increasing
// sequence numbers. A reader remembers the last number it saw and asks for
// everything after it (`Since`); if it fell more than kCapacity behind, it
// gets the newest kCapacity and a count of what it missed. So a slow reader
// (an SSE client) never slows the engine down: publishing is one short
// critical section, no allocation-heavy work, no waiting for readers.
//
// Thread-safe. Publishing is a leaf in the lock hierarchy: it is called
// while holding the pool or log mutex and takes no other lock.

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace minidb {

enum class EventType : std::uint8_t {
    kEvict = 0,       // a: page evicted, b: frame
    kPageWrite,       // a: page written to the data file
    kSplit,           // a: page that split, b: new right sibling (detail: "leaf" / "internal")
    kMerge,           // a: page that remained, b: page freed
    kNewRoot,         // a: new root page (tree got taller)
    kRootCollapse,    // a: new root page (tree got shorter)
    kLogFlush,        // a: durable end (LSN) after the flush
    kCheckpoint,      // a: checkpoint LSN
    kTxnCommit,       // a: transaction id
    kTxnAbort,        // a: transaction id
    kLockWait,        // a: transaction id (detail: resource)
    kDeadlock,        // a: victim transaction id
    kQuery,           // a: elapsed microseconds (detail: statement kind) - published by the server
    kCrashLab,        // detail: what happened - published by the server
    kCount            // number of types (not a type)
};

const char* ToString(EventType t);

struct Event {
    std::uint64_t seq = 0;
    std::int64_t time_ms = 0;    // milliseconds since the Unix epoch
    EventType type = EventType::kEvict;
    std::int64_t a = 0;
    std::int64_t b = 0;
    std::string detail;
};

class EventLog {
public:
    static constexpr std::size_t kCapacity = 4096;

    void Publish(EventType type, std::int64_t a = 0, std::int64_t b = 0, std::string detail = {});

    // Events with seq > `after`, oldest first, at most `max`. `*missed`
    // (optional) gets how many were already overwritten before being read.
    std::vector<Event> Since(std::uint64_t after, std::size_t max, std::uint64_t* missed = nullptr) const;

    // Sequence number of the newest event (0 = none yet).
    std::uint64_t LastSeq() const { return next_seq_.load() - 1; }

    // How many events of each type were ever published.
    std::uint64_t Count(EventType t) const { return counts_[static_cast<std::size_t>(t)].load(); }

private:
    mutable std::mutex mu_;
    std::vector<Event> ring_ = std::vector<Event>(kCapacity);
    std::atomic<std::uint64_t> next_seq_{1};
    std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(EventType::kCount)> counts_{};
};

}  // namespace minidb
