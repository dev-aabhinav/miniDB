#include "minidb/database.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>

#include "minidb/crc32.h"

namespace minidb {

namespace {

// Master record layout (24 bytes): magic(8) | checkpoint LSN(8) | crc32 of the first 16(4) | pad(4)
constexpr char kMasterMagic[8] = {'M', 'D', 'B', 'M', 'S', 'T', 'R', '1'};
constexpr std::size_t kMasterSize = 24;

std::string DirectoryOf(const std::string& path) {
    std::size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? "." : (slash == 0 ? "/" : path.substr(0, slash));
}

[[noreturn]] void ThrowErrno(const std::string& what) {
    throw std::runtime_error(what + ": " + std::strerror(errno));
}

}  // namespace


lsn_t Database::ReadMasterRecord(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return kInvalidLsn;   // never checkpointed
    }
    char buf[kMasterSize];
    ssize_t n = ::pread(fd, buf, sizeof(buf), 0);
    ::close(fd);

    if (n != static_cast<ssize_t>(kMasterSize) || std::memcmp(buf, kMasterMagic, 8) != 0) {
        return kInvalidLsn;
    }
    std::uint32_t crc;
    std::memcpy(&crc, buf + 16, 4);
    if (crc != Crc32(buf, 16)) {
        return kInvalidLsn;
    }
    lsn_t lsn;
    std::memcpy(&lsn, buf + 8, 8);
    return lsn;
}


void Database::WriteMasterRecord(const std::string& path, lsn_t checkpoint_lsn) {
    char buf[kMasterSize] = {};
    std::memcpy(buf, kMasterMagic, 8);
    std::memcpy(buf + 8, &checkpoint_lsn, 8);
    std::uint32_t crc = Crc32(buf, 16);
    std::memcpy(buf + 16, &crc, 4);

    // Atomic replace: write a temporary file, fsync it, rename it over the
    // old one, fsync the directory. rename() is atomic, so after a crash the
    // master record is either entirely old or entirely new, never half-written.
    const std::string tmp = path + ".tmp";
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) ThrowErrno("open " + tmp);
    if (::pwrite(fd, buf, sizeof(buf), 0) != static_cast<ssize_t>(sizeof(buf)) || ::fsync(fd) != 0) {
        ::close(fd);
        ThrowErrno("write " + tmp);
    }
    ::close(fd);

    if (::rename(tmp.c_str(), path.c_str()) != 0) ThrowErrno("rename " + tmp);

    // The rename itself is a change to the directory: fsync the directory so
    // the new name survives a power loss.
    int dir = ::open(DirectoryOf(path).c_str(), O_RDONLY | O_CLOEXEC);
    if (dir >= 0) {
        ::fsync(dir);
        ::close(dir);
    }
}


Database::Database(const std::string& prefix, DatabaseOptions options) : prefix_(prefix) {
    disk_ = std::make_unique<DiskManager>(prefix + ".db");
    log_ = std::make_unique<LogManager>(prefix + ".wal");
    log_->SetFsyncEnabled(options.fsync);
    if (options.durable_observer) log_->SetDurableObserver(options.durable_observer);
    if (options.append_observer) log_->SetAppendObserver(options.append_observer);
    if (options.restart_observer) log_->SetRestartObserver(options.restart_observer);
    truncate_log_ = options.truncate_log;

    bpm_ = std::make_unique<BufferPoolManager>(options.pool_frames, disk_.get(), options.policy, log_.get());
    // Recovery runs single-threaded and needs no locks: it uses a transaction
    // manager without a lock manager. Normal operation then gets one with.
    {
        TransactionManager recovery_txns(log_.get(), bpm_.get());
        RecoveryManager recovery(disk_.get(), log_.get(), bpm_.get(), &recovery_txns);
        recovery_ = recovery.Recover(ReadMasterRecord(prefix + ".master"));
        next_txn_id_after_recovery_ = recovery_txns.NextTxnId();
    }
    locks_ = std::make_unique<LockManager>(options.deadlock_detection_interval);
    txns_ = std::make_unique<TransactionManager>(log_.get(), bpm_.get(), locks_.get());
    // Events from here on (recovery's own page traffic is not shown live;
    // its summary is in LastRecovery()).
    bpm_->SetEventLog(&events_);
    log_->SetEventLog(&events_);
    locks_->SetEventLog(&events_);
    txns_->SetEventLog(&events_);
    txns_->SetNextTxnId(next_txn_id_after_recovery_);

    // Open the catalog (page 0), creating it in a new database.
    catalog_ = std::make_unique<minidb::Catalog>(this);

    // Start the new life from a clean checkpoint, so a crash soon after
    // opening does not have to repeat this recovery's work.
    Checkpoint();
}


Database::~Database() {
    try {
        Checkpoint();
    } catch (...) {
        // Nothing sensible to do in a destructor; the log still has everything
        // and the next open will recover.
    }
}


lsn_t Database::Checkpoint() {
    // Wait for running write operations to finish and keep new ones out: a
    // sharp checkpoint's promise ("every change before me is on disk") only
    // holds if no operation is half-done. Readers are not affected.
    std::unique_lock<std::shared_mutex> quiesce(bpm_->CheckpointLatch());

    // 1. WAL rule for everything we are about to write.
    log_->FlushAll();

    // 2. All changes so far reach the data file, and the data file is fsynced:
    //    from now on, no log record before the checkpoint is needed for REDO.
    bpm_->FlushAllPages();
    disk_->Sync();

    // 3. The checkpoint record lists running transactions (their older
    //    records are still needed for UNDO) and the next transaction id.
    //    The list is taken INSIDE the log's critical section, so no COMMIT
    //    can slip in between taking the list and placing the record.
    bool quiet = false;
    lsn_t lsn = log_->AppendCheckpoint([this, &quiet](LogRecord& record) {
        record.active_txns = txns_->ActiveTransactions();
        record.next_txn_id = txns_->NextTxnId();
        quiet = record.active_txns.empty();
    });
    log_->FlushUntil(lsn);

    // 4. Only now, with the checkpoint record durable, publish it.
    WriteMasterRecord(prefix_ + ".master", lsn);
    events_.Publish(EventType::kCheckpoint, static_cast<std::int64_t>(lsn));

    // 5. Truncate the log (M9) if nothing before the checkpoint can ever be
    //    needed: no transaction with records in the log is running (nothing to
    //    undo), every page change so far is on disk (nothing to redo), and
    //    writers are still held off by the checkpoint latch, so no record can
    //    follow the checkpoint record yet. The master record already points at
    //    the checkpoint, which is the first record of the new log: a crash
    //    before or after the switch finds a valid log either way.
    if (quiet && truncate_log_) {
        log_->RestartAt(lsn);
    }
    return lsn;
}

}  // namespace minidb
