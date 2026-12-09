#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>

#include "minidb/buffer_pool_manager.h"
#include "minidb/catalog.h"
#include "minidb/config.h"
#include "minidb/disk_manager.h"
#include "minidb/lock_manager.h"
#include "minidb/log_manager.h"
#include "minidb/recovery_manager.h"
#include "minidb/sql/stats.h"
#include "minidb/transaction.h"
#include "minidb/transaction_manager.h"

namespace minidb {

struct DatabaseOptions {
    std::size_t pool_frames = 1024;                        // 4 MB of buffer pool
    ReplacementPolicy policy = ReplacementPolicy::kLRU2;
    bool fsync = true;                                     // false: benchmarks only, NOT durable

    // How often the deadlock detector looks for cycles (0 = never; tests call
    // Locks()->RunDeadlockDetection() themselves).
    std::chrono::milliseconds deadlock_detection_interval{20};

    // Truncate the log at checkpoints where no transaction is running (M9).
    // Off only for tests and benchmarks that inspect the whole history.
    bool truncate_log = true;

    // Tests only (installed before recovery runs, so they see recovery too).
    std::function<void(lsn_t)> durable_observer;
    LogManager::AppendObserver append_observer;
    std::function<void(int)> restart_observer;   // steps of a log truncation
};


// One database = three files with a common prefix:
//
//   <prefix>.db      data pages (DiskManager)
//   <prefix>.wal     write-ahead log (LogManager)
//   <prefix>.master  LSN of the last complete checkpoint (tiny, replaced atomically)
//
// Opening runs crash recovery. Closing (the destructor) takes a checkpoint
// so the next open has almost nothing to recover. A crash (kill -9, power
// loss) skips the destructor: the next open recovers from the log.
//
// Not thread-safe.
class Database {
public:
    explicit Database(const std::string& prefix, DatabaseOptions options = {});
    ~Database();

    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    Transaction* Begin(IsolationLevel isolation = IsolationLevel::kSerializable) {
        return txns_->Begin(isolation);
    }
    void Commit(Transaction* txn) { txns_->Commit(txn); }
    void Abort(Transaction* txn) { txns_->Abort(txn); }

    // Sharp checkpoint. Must be called between operations (not inside one):
    //   1. force the log, 2. write every dirty page and fsync the data file,
    //   3. append CHECKPOINT (with the running transactions) and force it,
    //   4. point the master record at it.
    // Afterwards recovery starts reading the log at the checkpoint.
    lsn_t Checkpoint();

    BufferPoolManager* Bpm() { return bpm_.get(); }
    LogManager* Log() { return log_.get(); }
    DiskManager* Disk() { return disk_.get(); }
    TransactionManager* Txns() { return txns_.get(); }
    LockManager* Locks() { return locks_.get(); }
    // Tables and indexes (M5). Created with the database (page 0).
    minidb::Catalog* Catalog() { return catalog_.get(); }
    // Engine events for the live dashboard (M7).
    EventLog* Events() { return &events_; }

    // Table statistics for the SQL planner (M6), shared by all sessions.
    sql::StatsManager* Stats() { return &stats_; }

    // What the recovery at open did (empty-ish for a fresh database).
    const RecoveryStats& LastRecovery() const { return recovery_; }

    const std::string& Prefix() const { return prefix_; }

    // The master record: LSN of the last complete checkpoint, or kInvalidLsn
    // if the file is missing or damaged (then recovery scans the whole log).
    static lsn_t ReadMasterRecord(const std::string& path);
    static void WriteMasterRecord(const std::string& path, lsn_t checkpoint_lsn);

private:
    std::string prefix_;
    EventLog events_;   // first: every component below may point to it
    bool truncate_log_ = true;

    // Declaration order = construction order; destruction runs in REVERSE.
    // The buffer pool must be destroyed (it flushes dirty pages, which needs
    // the log for the WAL rule) before the log manager and the disk manager.
    std::unique_ptr<DiskManager> disk_;
    std::unique_ptr<LogManager> log_;
    std::unique_ptr<BufferPoolManager> bpm_;
    std::unique_ptr<LockManager> locks_;            // destroyed after txns_ (which points to it)
    std::unique_ptr<TransactionManager> txns_;
    std::unique_ptr<minidb::Catalog> catalog_;      // destroyed first: its heaps and trees use the pool
    sql::StatsManager stats_;                       // after catalog_: refers to its TableInfo objects

    RecoveryStats recovery_;
    txn_id_t next_txn_id_after_recovery_ = 1;
};

}  // namespace minidb
