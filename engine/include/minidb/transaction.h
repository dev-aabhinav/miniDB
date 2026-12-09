#pragma once

#include <atomic>
#include <unordered_map>

#include "minidb/config.h"
#include "minidb/lock_types.h"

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
// Isolation (M4): transactions that go through TransactionalTree take locks
// (strict two-phase locking): every lock is kept until commit or abort.
// Code that uses BPlusTree directly bypasses locking and must keep
// concurrent transactions on disjoint keys itself.
struct Transaction {
    explicit Transaction(txn_id_t txn_id, IsolationLevel level = IsolationLevel::kSerializable)
        : id(txn_id), isolation(level) {}

    txn_id_t id;
    IsolationLevel isolation;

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

    // Locks this transaction holds, and in which mode. Touched only by the
    // thread running the transaction (inside LockManager calls, under the
    // lock manager's mutex).
    std::unordered_map<ResourceId, LockMode, ResourceIdHash> locks;

    // Set by the deadlock detector (another thread) when this transaction was
    // chosen to break a deadlock. Its pending and future lock requests fail
    // with TransactionAbortedError; the caller must then Abort it.
    std::atomic<bool> deadlock_victim{false};
};

}  // namespace minidb
