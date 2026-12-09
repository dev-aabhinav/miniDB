#pragma once

#include <atomic>

#include "minidb/config.h"

namespace minidb {

enum class TransactionState {
    kRunning,
    kCommitted,
    kAborted,
};


// One transaction's bookkeeping for logging and rollback.
//
// prev_lsn links the transaction's log records backwards: every record a
// transaction appends stores the LSN of its previous record, so rollback
// (and recovery's undo pass) can walk this one transaction's history from
// newest to oldest without scanning the whole log.
//
// Still no locking in M3: transactions are not isolated from each other yet
// (strict 2PL arrives in M4). Code that runs several transactions at once
// must not let them touch the same keys.
struct Transaction {
    explicit Transaction(txn_id_t txn_id) : id(txn_id) {}

    txn_id_t id;

    // LSN of this transaction's latest log record. Written only by the thread
    // running the transaction (inside LogManager::Append), but READ by a
    // checkpoint running in another thread, hence atomic.
    std::atomic<lsn_t> prev_lsn{kInvalidLsn};

    // Set (under the log mutex) when this transaction's COMMIT or ABORT record
    // has been appended. A checkpoint must not list such a transaction as
    // running: recovery starts reading after the checkpoint, would never see
    // the COMMIT, and would roll a committed transaction back.
    std::atomic<bool> end_logged{false};

    TransactionState state = TransactionState::kRunning;

    // True while rollback runs an inverse operation (e.g. Remove to undo an
    // Insert). Index code must not write an OP_END for such an operation:
    // the rollback writes a CLR for it instead, and a CLR is never undone.
    bool compensating = false;

    // While compensating: the undo_next of the CLR that the inverse operation
    // writes at its end (while it still holds its page latches; see
    // BPlusTree::LogOperationEnd).
    lsn_t compensation_undo_next = kInvalidLsn;
};

}  // namespace minidb
