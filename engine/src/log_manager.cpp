#include "minidb/log_manager.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>

namespace minidb {

namespace {

[[noreturn]] void ThrowErrno(const std::string& what) {
    throw std::runtime_error(what + ": " + std::strerror(errno));
}

// "MDBWAL01" + format version 1 + reserved.
constexpr char kMagic[8] = {'M', 'D', 'B', 'W', 'A', 'L', '0', '1'};

void WriteAll(int fd, const char* data, std::size_t len, off_t offset) {
    std::size_t done = 0;
    while (done < len) {
        ssize_t n = ::pwrite(fd, data + done, len - done, offset + static_cast<off_t>(done));
        if (n < 0) {
            if (errno == EINTR) continue;
            ThrowErrno("log pwrite");
        }
        done += static_cast<std::size_t>(n);
    }
}

// Reads up to len bytes; returns how many were read (fewer at end of file).
std::size_t ReadUpTo(int fd, char* out, std::size_t len, off_t offset) {
    std::size_t done = 0;
    while (done < len) {
        ssize_t n = ::pread(fd, out + done, len - done, offset + static_cast<off_t>(done));
        if (n < 0) {
            if (errno == EINTR) continue;
            ThrowErrno("log pread");
        }
        if (n == 0) break;   // end of file
        done += static_cast<std::size_t>(n);
    }
    return done;
}

}  // namespace


LogManager::LogManager(const std::string& path) : path_(path) {
    fd_ = ::open(path_.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);   // O_CLOEXEC: see DiskManager
    if (fd_ < 0) {
        ThrowErrno("open " + path_);
    }

    struct stat st {};
    if (::fstat(fd_, &st) != 0) {
        ::close(fd_);
        ThrowErrno("fstat " + path_);
    }

    if (st.st_size < static_cast<off_t>(kLogFileHeaderSize)) {
        // New log (or one that crashed before its header was complete:
        // then it cannot contain any record either). Write the header and
        // make it durable before anything else is appended.
        char header[kLogFileHeaderSize] = {};
        std::memcpy(header, kMagic, sizeof(kMagic));
        header[8] = 1;   // format version
        WriteAll(fd_, header, sizeof(header), 0);
        if (::ftruncate(fd_, static_cast<off_t>(kLogFileHeaderSize)) != 0 || ::fsync(fd_) != 0) {
            ::close(fd_);
            ThrowErrno("init " + path_);
        }
        next_lsn_.store(kLogFileHeaderSize);
    } else {
        char header[kLogFileHeaderSize];
        ReadUpTo(fd_, header, sizeof(header), 0);
        if (std::memcmp(header, kMagic, sizeof(kMagic)) != 0) {
            ::close(fd_);
            throw std::runtime_error(path_ + " is not a miniDB log file");
        }
        // Until recovery has scanned it, assume the whole file is log.
        next_lsn_.store(static_cast<lsn_t>(st.st_size));

        // Everything in the file is about to be treated as durable (see
        // durable_end_ below), and recovery will act on it: redo may write
        // data pages built from these records. But a killed process can leave
        // log bytes that reached the OS and were never fsynced. If they were
        // lost in a power failure AFTER recovery wrote such pages, the data
        // file would hold changes whose log records are gone (the WAL rule
        // broken one level up). So make them durable first. (PostgreSQL
        // fsyncs its whole data directory at startup after a crash, for the
        // same reason.) Found by the 4-thread power-loss crash test.
        if (::fsync(fd_) != 0) {
            ::close(fd_);
            ThrowErrno("fsync " + path_);
        }
    }

    written_end_ = next_lsn_.load();
    durable_end_.store(written_end_);
    buffer_.reserve(kBufferSize);
}


LogManager::~LogManager() {
    try {
        FlushAll();   // no other thread may use a log manager that is being destroyed
    } catch (...) {
        // Destructors must not throw; a failed final flush only loses records
        // that no committed transaction depends on (commits flush themselves).
    }
    if (fd_ >= 0) {
        ::close(fd_);
    }
}


lsn_t LogManager::Append(LogRecord& record, Transaction* txn) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        AppendLocked(record, txn);
    }

    // Outside the lock: the test observer may call FlushAll(), which takes
    // the same (non-recursive) mutex.
    if (append_observer_) {
        append_observer_(*this, record);
    }
    return record.lsn;
}


lsn_t LogManager::AppendCheckpoint(const std::function<void(LogRecord&)>& fill) {
    LogRecord record;
    {
        std::lock_guard<std::mutex> lock(mu_);
        record.type = LogRecordType::kCheckpoint;
        fill(record);
        AppendLocked(record, nullptr);
    }
    if (append_observer_) {
        append_observer_(*this, record);
    }
    return record.lsn;
}


lsn_t LogManager::AppendLocked(LogRecord& record, Transaction* txn) {
    {
        // Make room first. A record never straddles a buffer write, which keeps
        // ReadRecord simple: a record is either entirely in the file or entirely
        // in the buffer.
        if (buffer_.size() + kMaxLogRecordSize > kBufferSize) {
            WriteBuffer();
        }

        record.lsn = next_lsn_.load();
        if (txn != nullptr) {
            // A transaction is used by one thread at a time, so its prev_lsn
            // is not shared; it is updated here only so the chain is linked
            // in the same critical section that assigns the LSN.
            record.txn_id = txn->id;
            record.prev_lsn = txn->prev_lsn.load();
            txn->prev_lsn.store(record.lsn);
            if (record.type == LogRecordType::kCommit || record.type == LogRecordType::kAbort) {
                txn->end_logged.store(true);
            }
        }

        SerializeLogRecord(record, &buffer_);

        next_lsn_.store(record.lsn + record.size);
        recent_[recent_next_++ % recent_.size()] = record.lsn;
        ++num_records_;
        bytes_appended_ += record.size;
    }
    return record.lsn;
}


void LogManager::WriteBuffer() {
    if (buffer_.empty()) {
        return;
    }
    WriteAll(fd_, buffer_.data(), buffer_.size(), static_cast<off_t>(written_end_));
    written_end_ += buffer_.size();
    buffer_.clear();   // keeps its capacity: no reallocation on the next append
}


void LogManager::Sync() {
    if (fsync_enabled_) {
        if (::fsync(fd_) != 0) {
            ThrowErrno("log fsync");
        }
        ++num_fsyncs_;
    }
    // Observer first, then publish: once durable_end_ changes, other threads'
    // FlushUntil can return without the lock (and their commits count as
    // done), so the observer must already know these bytes are durable.
    // The other order let a crash test cut away an acknowledged commit when a
    // kill landed between the two lines.
    if (durable_observer_) {
        durable_observer_(written_end_);
    }
    durable_end_.store(written_end_);
    if (events_ != nullptr) events_->Publish(EventType::kLogFlush, static_cast<std::int64_t>(written_end_));
}


void LogManager::FlushUntil(lsn_t lsn) {
    // durable_end_ is the END of the durable bytes; a record that starts
    // before it was written whole (buffers are written whole), so it is durable.
    // Checked once without the lock (cheap common case) and again with it
    // (another thread may have flushed while we waited for the lock).
    if (lsn < durable_end_.load()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (lsn < durable_end_.load()) {
        return;
    }
    WriteBuffer();
    Sync();
}


void LogManager::FlushAll() {
    std::lock_guard<std::mutex> lock(mu_);
    FlushAllLocked();
}


void LogManager::FlushAllLocked() {
    if (durable_end_.load() == next_lsn_.load()) {
        return;
    }
    WriteBuffer();
    Sync();
}


std::optional<LogRecord> LogManager::ReadRecord(lsn_t lsn) {
    std::lock_guard<std::mutex> lock(mu_);
    if (lsn < kLogFileHeaderSize || lsn >= next_lsn_.load()) {
        return std::nullopt;
    }

    // Still in the buffer (appended but not yet written)?
    if (lsn >= written_end_) {
        std::size_t pos = lsn - written_end_;
        return DeserializeLogRecord(buffer_.data() + pos, buffer_.size() - pos);
    }

    // In the file: read the fixed header to learn the size, then the rest.
    char header[kLogRecordHeaderSize];
    if (ReadUpTo(fd_, header, sizeof(header), static_cast<off_t>(lsn)) < sizeof(header)) {
        return std::nullopt;
    }
    std::uint32_t size;
    std::memcpy(&size, header, sizeof(size));
    if (size < kLogRecordHeaderSize || size > kMaxLogRecordSize) {
        return std::nullopt;
    }

    std::vector<char> bytes(size);
    std::size_t got = ReadUpTo(fd_, bytes.data(), size, static_cast<off_t>(lsn));
    std::optional<LogRecord> record = DeserializeLogRecord(bytes.data(), got);

    // The LSN stored inside must match where we found it. Catches reading
    // from a wrong position that happens to look like a record.
    if (record && record->lsn != lsn) {
        return std::nullopt;
    }
    return record;
}


void LogManager::TruncateTo(lsn_t end) {
    std::lock_guard<std::mutex> lock(mu_);
    if (end < kLogFileHeaderSize || end > next_lsn_.load()) {
        throw std::invalid_argument("LogManager::TruncateTo: bad offset");
    }
    WriteBuffer();
    if (::ftruncate(fd_, static_cast<off_t>(end)) != 0) {
        ThrowErrno("log ftruncate");
    }
    next_lsn_.store(end);
    written_end_ = end;
    Sync();
}

std::vector<lsn_t> LogManager::RecentLsns() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<lsn_t> out;
    for (std::size_t i = 0; i < recent_.size(); ++i) {
        lsn_t lsn = recent_[(recent_next_ + i) % recent_.size()];
        if (lsn != kInvalidLsn && lsn < next_lsn_.load()) out.push_back(lsn);
    }
    return out;
}

}  // namespace minidb
