#include "minidb/log_manager.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace minidb {

namespace {

[[noreturn]] void ThrowErrno(const std::string& what) {
    throw std::runtime_error(what + ": " + std::strerror(errno));
}

// File header: "MDBWAL01", then the format version at byte 8.
//   version 1 (before M9): 16 bytes, LSN = file offset (base 16).
//   version 2 (M9):        24 bytes, bytes 16..23 = base LSN (the LSN of the
//                          first byte after the header), little-endian.
constexpr char kMagic[8] = {'M', 'D', 'B', 'W', 'A', 'L', '0', '1'};

void FsyncDirectoryOf(const std::string& path) {
    std::size_t slash = path.rfind('/');
    std::string dir = slash == std::string::npos ? "." : path.substr(0, slash);
    int fd = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) ThrowErrno("open directory " + dir);
    int rc = ::fsync(fd);
    ::close(fd);
    if (rc != 0) ThrowErrno("fsync directory " + dir);
}

std::string MakeHeader(lsn_t base) {
    std::string h(LogManager::kLogFileHeaderSize, '\0');
    std::memcpy(&h[0], kMagic, sizeof(kMagic));
    h[8] = 2;   // format version
    std::memcpy(&h[16], &base, sizeof(base));
    return h;
}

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

// Reads a log file's header: its size and base LSN. False if the file is
// too short to have a complete header (a log whose creation was cut short:
// it cannot hold any record yet). Throws if it is not a miniDB log.
bool ReadHeader(int fd, off_t file_size, const std::string& path, std::size_t* header_size, lsn_t* base) {
    if (file_size < static_cast<off_t>(LogManager::kLogFileHeaderSizeV1)) return false;
    char h[LogManager::kLogFileHeaderSize] = {};
    ReadUpTo(fd, h, sizeof(h), 0);
    if (std::memcmp(h, kMagic, sizeof(kMagic)) != 0) {
        throw std::runtime_error(path + " is not a miniDB log file");
    }
    if (h[8] == 1) {
        *header_size = LogManager::kLogFileHeaderSizeV1;
        *base = LogManager::kLogFileHeaderSizeV1;
        return true;
    }
    if (h[8] == 2) {
        if (file_size < static_cast<off_t>(LogManager::kLogFileHeaderSize)) return false;
        *header_size = LogManager::kLogFileHeaderSize;
        std::memcpy(base, h + 16, sizeof(*base));
        return true;
    }
    throw std::runtime_error(path + ": unknown log format version " + std::to_string(static_cast<int>(h[8])));
}

}  // namespace


std::uint64_t LogManager::FileOffsetOf(const std::string& path, lsn_t lsn) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) ThrowErrno("open " + path);
    struct stat st {};
    ::fstat(fd, &st);
    std::size_t hs = kLogFileHeaderSize;
    lsn_t base = kLogFileHeaderSize;
    bool ok = ReadHeader(fd, st.st_size, path, &hs, &base);
    ::close(fd);
    if (!ok || lsn < base) throw std::invalid_argument("FileOffsetOf: LSN not in " + path);
    return hs + (lsn - base);
}


lsn_t LogManager::EndLsnOf(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) ThrowErrno("open " + path);
    struct stat st {};
    ::fstat(fd, &st);
    std::size_t hs = kLogFileHeaderSize;
    lsn_t base = kLogFileHeaderSize;
    bool ok = ReadHeader(fd, st.st_size, path, &hs, &base);
    ::close(fd);
    if (!ok) return kLogFileHeaderSize;
    return base + (static_cast<lsn_t>(st.st_size) - hs);
}


LogManager::LogManager(const std::string& path) : path_(path) {
    // A leftover from a truncation that crashed before its rename: the old
    // log is still in place and complete; the half-written copy is useless.
    std::remove((path_ + ".tmp").c_str());

    fd_ = ::open(path_.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);   // O_CLOEXEC: see DiskManager
    if (fd_ < 0) {
        ThrowErrno("open " + path_);
    }

    struct stat st {};
    if (::fstat(fd_, &st) != 0) {
        ::close(fd_);
        ThrowErrno("fstat " + path_);
    }

    std::size_t hs = kLogFileHeaderSize;
    lsn_t base = kLogFileHeaderSize;
    bool has_header;
    try {
        has_header = ReadHeader(fd_, st.st_size, path_, &hs, &base);
    } catch (...) {
        ::close(fd_);
        throw;
    }
    if (!has_header) {
        // New log (or one that crashed before its header was complete:
        // then it cannot contain any record either). Write the header and
        // make it durable before anything else is appended.
        std::string header = MakeHeader(kLogFileHeaderSize);
        WriteAll(fd_, header.data(), header.size(), 0);
        if (::ftruncate(fd_, static_cast<off_t>(kLogFileHeaderSize)) != 0 || ::fsync(fd_) != 0) {
            ::close(fd_);
            ThrowErrno("init " + path_);
        }
        header_size_ = kLogFileHeaderSize;
        base_lsn_.store(kLogFileHeaderSize);
        next_lsn_.store(kLogFileHeaderSize);
    } else {
        header_size_ = hs;
        base_lsn_.store(base);
        // Until recovery has scanned it, assume the whole file is log.
        next_lsn_.store(base + (static_cast<lsn_t>(st.st_size) - hs));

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
    // Lazy BEGIN (M9): a transaction's first record is preceded by its BEGIN,
    // in the same critical section, so the log looks exactly as if BEGIN had
    // been written at the start. Read-only transactions never get here. (Test
    // observers are not told about this BEGIN: none of them watches BEGINs.)
    if (txn != nullptr && txn->prev_lsn.load() == kInvalidLsn && record.type != LogRecordType::kBegin) {
        LogRecord begin;
        begin.type = LogRecordType::kBegin;
        AppendLocked(begin, txn);
    }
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
    WriteAll(fd_, buffer_.data(), buffer_.size(), Offset(written_end_));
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
    if (lsn < base_lsn_.load() || lsn >= next_lsn_.load()) {
        return std::nullopt;   // before the log's start (truncated away) or past its end
    }

    // Still in the buffer (appended but not yet written)?
    if (lsn >= written_end_) {
        std::size_t pos = lsn - written_end_;
        return DeserializeLogRecord(buffer_.data() + pos, buffer_.size() - pos);
    }

    // In the file: read the fixed header to learn the size, then the rest.
    char header[kLogRecordHeaderSize];
    if (ReadUpTo(fd_, header, sizeof(header), Offset(lsn)) < sizeof(header)) {
        return std::nullopt;
    }
    std::uint32_t size;
    std::memcpy(&size, header, sizeof(size));
    if (size < kLogRecordHeaderSize || size > kMaxLogRecordSize) {
        return std::nullopt;
    }

    std::vector<char> bytes(size);
    std::size_t got = ReadUpTo(fd_, bytes.data(), size, Offset(lsn));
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
    if (end < base_lsn_.load() || end > next_lsn_.load()) {
        throw std::invalid_argument("LogManager::TruncateTo: bad offset");
    }
    WriteBuffer();
    // Tell the test observer the new durable end BEFORE shrinking the file.
    // The bytes after `end` are a torn record: never usable, about to go. The
    // other order left a window (kill between ftruncate and Sync's report) in
    // which a crash test believed bytes were durable that no longer existed:
    // its simulated power loss then extended the file with zeros. Found in M9
    // when the crash tests started checking "durable end <= end of file".
    if (durable_observer_) durable_observer_(end);
    if (::ftruncate(fd_, Offset(end)) != 0) {
        ThrowErrno("log ftruncate");
    }
    next_lsn_.store(end);
    written_end_ = end;
    Sync();
}

std::uint64_t LogManager::RestartAt(lsn_t checkpoint_lsn) {
    std::lock_guard<std::mutex> lock(mu_);
    if (checkpoint_lsn < base_lsn_.load() || checkpoint_lsn >= next_lsn_.load()) return 0;
    FlushAllLocked();
    // The checkpoint record must be the LAST record: anything after it would
    // be lost by keeping only that record. If something slipped in, keep the
    // log as it is; the next quiet checkpoint will truncate.
    char rh[kLogRecordHeaderSize];
    if (ReadUpTo(fd_, rh, sizeof(rh), Offset(checkpoint_lsn)) < sizeof(rh)) return 0;
    std::uint32_t size;
    std::memcpy(&size, rh, sizeof(size));
    if (size < kLogRecordHeaderSize || size > kMaxLogRecordSize || checkpoint_lsn + size != next_lsn_.load()) return 0;
    std::vector<char> record(size);
    if (ReadUpTo(fd_, record.data(), size, Offset(checkpoint_lsn)) < size) return 0;

    // 1. The new log, complete and durable, under another name.
    const std::string tmp = path_ + ".tmp";
    int nfd = ::open(tmp.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (nfd < 0) ThrowErrno("open " + tmp);
    try {
        std::string header = MakeHeader(checkpoint_lsn);
        WriteAll(nfd, header.data(), header.size(), 0);
        WriteAll(nfd, record.data(), record.size(), static_cast<off_t>(header.size()));
        if (::fsync(nfd) != 0) ThrowErrno("fsync " + tmp);
    } catch (...) {
        ::close(nfd);
        std::remove(tmp.c_str());
        throw;
    }
    if (restart_observer_) restart_observer_(1);

    // 2. Atomic replace: from here on, the new log is THE log. Then make the
    //    rename itself durable (it is an update of the directory).
    if (::rename(tmp.c_str(), path_.c_str()) != 0) {
        ::close(nfd);
        ThrowErrno("rename " + tmp);
    }
    if (restart_observer_) restart_observer_(2);
    FsyncDirectoryOf(path_);

    // 3. Continue on the new file. LSNs are unchanged: the next record goes
    //    right after the checkpoint record, at the same LSN as before.
    const std::uint64_t before = static_cast<std::uint64_t>(Offset(next_lsn_.load()));
    ::close(fd_);
    fd_ = nfd;
    header_size_ = kLogFileHeaderSize;
    base_lsn_.store(checkpoint_lsn);
    truncations_.fetch_add(1);
    const std::uint64_t after = static_cast<std::uint64_t>(Offset(next_lsn_.load()));
    return before > after ? before - after : 0;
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
