#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "minidb/buffer_pool_manager.h"
#include "minidb/config.h"
#include "minidb/events.h"
#include "minidb/lock_manager.h"
#include "minidb/log_manager.h"
#include "minidb/transaction.h"

namespace minidb {

// Starts, commits and rolls back transactions (M2: logging only; locks come in M4).
//
// Owns every running Transaction. A Transaction* returned by Begin() stays
// valid until Commit() or Abort() returns; after that it must not be used.
//
// Thread-safe (M3): a mutex protects the table of running transactions and
// the id counter. One Transaction is used by one thread at a time.
class TransactionManager {
public:
    // lock_manager may be null (no locking, e.g. during recovery).
    TransactionManager(LogManager* log_manager, BufferPoolManager* bpm, LockManager* lock_manager = nullptr)
        : log_(log_manager), bpm_(bpm), locks_(lock_manager) {}

    // Appends BEGIN and returns the new transaction.
    Transaction* Begin(IsolationLevel isolation = IsolationLevel::kSerializable);

    // Appends COMMIT and forces the log to disk up to it. Only when this
    // returns is the transaction durable: that fsync is the moment of commit.
    // Then (and only then) its locks are released: strict 2PL. Releasing
    // before the commit is durable would let others read data that a crash
    // could still take away.
    void Commit(Transaction* txn);

    // Undoes every change of the transaction (newest first, writing
    // compensation records), then appends ABORT, then releases its locks.
    // The locks are what make logical undo safe: nobody else can have changed
    // the keys this transaction wrote.
    void Abort(Transaction* txn);

    void SetEventLog(EventLog* events) { events_ = events; }

    // True while the transaction is running or rolling back; false once its
    // COMMIT is durable or its rollback finished (it has left the table), or
    // if it never existed. The table heap reclaims a tombstone only when its
    // deleting transaction is no longer active.
    bool IsActive(txn_id_t id) const {
        std::lock_guard<std::mutex> lock(mu_);
        return active_.count(id) > 0;
    }

    // (txn id, last LSN) of every running transaction, for checkpoints.
    std::vector<std::pair<txn_id_t, lsn_t>> ActiveTransactions() const;

    // --- recovery support ---

    // Re-creates a transaction that was running at the crash ("loser"),
    // with its last LSN, so the undo pass can roll it back.
    Transaction* Adopt(txn_id_t id, lsn_t last_lsn);

    // Appends ABORT for a loser whose undo is complete and forgets it.
    void FinishRollback(Transaction* txn);

    txn_id_t NextTxnId() const {
        std::lock_guard<std::mutex> lock(mu_);
        return next_txn_id_;
    }
    void SetNextTxnId(txn_id_t id) {
        std::lock_guard<std::mutex> lock(mu_);
        next_txn_id_ = id;
    }

private:
    LogManager* log_;
    BufferPoolManager* bpm_;
    LockManager* locks_;
    EventLog* events_ = nullptr;
    mutable std::mutex mu_;   // mutable: locked in const getters too
    txn_id_t next_txn_id_ = 1;
    std::map<txn_id_t, std::unique_ptr<Transaction>> active_;
};

}  // namespace minidb
