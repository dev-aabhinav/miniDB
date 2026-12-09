#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "minidb/buffer_pool_manager.h"
#include "minidb/config.h"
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
    TransactionManager(LogManager* log_manager, BufferPoolManager* bpm)
        : log_(log_manager), bpm_(bpm) {}

    // Appends BEGIN and returns the new transaction.
    Transaction* Begin();

    // Appends COMMIT and forces the log to disk up to it. Only when this
    // returns is the transaction durable: that fsync is the moment of commit.
    void Commit(Transaction* txn);

    // Undoes every change of the transaction (newest first, writing
    // compensation records), then appends ABORT.
    void Abort(Transaction* txn);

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
    mutable std::mutex mu_;   // mutable: locked in const getters too
    txn_id_t next_txn_id_ = 1;
    std::map<txn_id_t, std::unique_ptr<Transaction>> active_;
};

}  // namespace minidb
