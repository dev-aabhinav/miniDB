#pragma once

#include <sys/types.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "minidb/config.h"
#include "minidb/events.h"
#include "minidb/log_record.h"
#include "minidb/transaction.h"

namespace minidb {

// The write-ahead log: an append-only file of log records.
//
//   [24-byte file header: magic, version 2, base LSN][record][record] ...
//    ^ offset 0                                       ^ LSN = base LSN
//
// LSNs grow with every append, forever: LSN x is at file offset
// 24 + (x - base). In a new log base = 24, so LSN = file offset. M9 added
// truncation: at a checkpoint taken while no transaction has anything in the
// log, every earlier record is useless (all pages are on disk, nothing to
// undo), so the log is rewritten to start at that checkpoint record (base =
// its LSN) and the file shrinks; LSNs keep growing, so page LSNs already on
// disk still compare correctly with new records. Logs of format version 1
// (16-byte header, no base, before M9) are read as base = 16.
//
// Appends go into an in-memory buffer (cheap). The buffer reaches the file:
//   - when it is full (write only, no fsync),
//   - in FlushUntil(lsn): on commit, and by the buffer pool before it
//     writes a dirty page whose page_lsn is not durable yet (the WAL rule).
//     FlushUntil writes the buffer and calls fsync.
//
// Three positions, always written_end <= next_lsn and durable_end <= written_end:
//   durable_end  : everything before it has been fsynced (survives power loss)
//   written_end  : everything before it has been handed to the OS (survives a
//                  process crash, maybe not a power loss)
//   next_lsn     : where the next record will go (buffer holds [written_end, next_lsn))
//
// Thread-safe (M3): one mutex serializes appends, flushes and reads. It is
// held DURING the fsync in FlushUntil, so while one commit waits for the
// disk, every other thread's append waits too. Group commit (let appends
// continue during the fsync and let one fsync cover many commits) is the
// known next step.
class LogManager {
public:
    // Opens the log, creating it (with its file header) if it does not exist.
    // An existing log is NOT validated here: recovery scans it and calls
    // TruncateTo() to cut off a torn tail.
    explicit LogManager(const std::string& path);

    // Writes and fsyncs whatever is buffered (a clean shutdown).
    ~LogManager();

    LogManager(const LogManager&) = delete;
    LogManager& operator=(const LogManager&) = delete;

    // Assigns the next LSN to `record`, links it to the transaction's
    // previous record (if txn != nullptr) and buffers it. Returns the LSN.
    lsn_t Append(LogRecord& record, Transaction* txn);

    // Appends a CHECKPOINT record whose contents are filled by `fill` WHILE
    // the log mutex is held. No other record can be appended in between, so
    // the list of running transactions `fill` collects is exactly right as of
    // the checkpoint's position in the log. Returns its LSN.
    lsn_t AppendCheckpoint(const std::function<void(LogRecord&)>& fill);

    // Makes every record with LSN <= lsn durable (write buffer + fsync).
    // Returns immediately if that is already true.
    void FlushUntil(lsn_t lsn);

    // Makes everything appended so far durable.
    void FlushAll();

    // Reads the record at `lsn` (from the buffer or the file).
    // nullopt if there is no valid record there.
    std::optional<LogRecord> ReadRecord(lsn_t lsn);

    // Recovery only: everything from `end` on is garbage (a torn tail).
    // Shrinks the file and continues appending at `end`.
    void TruncateTo(lsn_t end);

    // Truncation (M9). The caller guarantees that NO record before
    // `checkpoint_lsn` will ever be needed again (Database::Checkpoint calls
    // it only when the checkpoint lists no running transaction, with all
    // pages flushed and writers held off), and that the checkpoint record is
    // the last record in the log. Rewrites the log as just that record:
    // a new file is written and fsynced, then renamed over the old one (an
    // atomic replace), then the directory is fsynced. A crash at any moment
    // leaves either the old log or the new one, both valid. Returns the bytes
    // removed (0 if the checkpoint is not the last record: nothing is done).
    std::uint64_t RestartAt(lsn_t checkpoint_lsn);

    lsn_t FirstLsn() const { return base_lsn_.load(); }
    lsn_t NextLsn() const { return next_lsn_.load(); }
    lsn_t DurableEnd() const { return durable_end_.load(); }

    // Benchmarks only: skip fsync (to measure what it costs). With this off,
    // commits are NOT durable against power loss.
    void SetFsyncEnabled(bool enabled) { fsync_enabled_ = enabled; }

    // Tests only: called with the new durable end after every fsync. The
    // crash test publishes it to shared memory so the parent process can
    // simulate a power loss by cutting the log back to that point.
    // The observer is told the CURRENT durable end at once (everything found
    // in the file at open is durable: the constructor fsyncs it), then after
    // every sync.
    void SetDurableObserver(std::function<void(lsn_t)> observer) {
        std::lock_guard<std::mutex> lock(mu_);
        durable_observer_ = std::move(observer);
        if (durable_observer_) durable_observer_(durable_end_.load());
    }

    // Tests only: called after every append with this log manager and the
    // appended record. Crash tests use it to kill the process at an exact
    // point, e.g. in the middle of a split (flushing the log first if they
    // want the records so far to be durable).
    using AppendObserver = std::function<void(LogManager&, const LogRecord&)>;
    void SetAppendObserver(AppendObserver observer) { append_observer_ = std::move(observer); }

    // Counters for benchmarks and the dashboard.
    std::uint64_t NumRecords() const { return num_records_.load(); }
    // LSNs of the last (up to) 64 records appended, oldest first, for the
    // dashboard's "log tail" view (read them with ReadRecord).
    std::vector<lsn_t> RecentLsns() const;

    void SetEventLog(EventLog* events) { events_ = events; }
    std::uint64_t NumFsyncs() const { return num_fsyncs_.load(); }
    std::uint64_t BytesAppended() const { return bytes_appended_.load(); }

    // Tests only: called at each step of RestartAt (1 = new file written and
    // fsynced, 2 = renamed over the old log), so crash tests can kill the
    // process exactly there.
    void SetRestartObserver(std::function<void(int)> observer) { restart_observer_ = std::move(observer); }

    // Tests that cut the log file by hand (simulated power loss) need to map
    // between LSNs and file offsets of a log on disk. Read from its header.
    static std::uint64_t FileOffsetOf(const std::string& path, lsn_t lsn);
    static lsn_t EndLsnOf(const std::string& path);   // LSN just past the file's last byte

    std::uint64_t Truncations() const { return truncations_.load(); }

    static constexpr std::size_t kLogFileHeaderSize = 24;     // format version 2
    static constexpr std::size_t kLogFileHeaderSizeV1 = 16;   // before M9
    static constexpr std::size_t kBufferSize = 1 << 20;   // 1 MiB, far above kMaxLogRecordSize

private:
    // All require mu_ to be held.
    lsn_t AppendLocked(LogRecord& record, Transaction* txn);
    void WriteBuffer();   // buffer -> file, no fsync
    void Sync();
    void FlushAllLocked();
    // File offset of `lsn` in the open log.
    off_t Offset(lsn_t lsn) const { return static_cast<off_t>(header_size_ + (lsn - base_lsn_.load())); }

    std::string path_;
    int fd_ = -1;
    std::size_t header_size_ = kLogFileHeaderSize;
    std::atomic<lsn_t> base_lsn_{kLogFileHeaderSize};   // LSN of the first byte after the header
    std::function<void(int)> restart_observer_;
    std::atomic<std::uint64_t> truncations_{0};

    mutable std::mutex mu_;   // mutable: const readers (RecentLsns) lock it too

    std::vector<char> buffer_;          // bytes [written_end_, next_lsn_)
    // Changed only under mu_; atomic so that NextLsn()/DurableEnd() can be
    // read cheaply without it (the buffer pool checks DurableEnd often).
    std::atomic<lsn_t> next_lsn_{0};
    lsn_t written_end_ = 0;
    std::atomic<lsn_t> durable_end_{0};

    bool fsync_enabled_ = true;
    std::function<void(lsn_t)> durable_observer_;
    AppendObserver append_observer_;

    std::atomic<std::uint64_t> num_records_{0};
    std::atomic<std::uint64_t> num_fsyncs_{0};
    EventLog* events_ = nullptr;
    std::vector<lsn_t> recent_ = std::vector<lsn_t>(64, kInvalidLsn);   // ring, under mu_
    std::size_t recent_next_ = 0;
    std::atomic<std::uint64_t> bytes_appended_{0};
};

}  // namespace minidb
