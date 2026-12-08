#pragma once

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
// M2 has no locking: transactions are not isolated from each other yet
// (strict 2PL arrives in M4). Code that runs several transactions at once
// must not let them touch the same keys.
struct Transaction {
    explicit Transaction(txn_id_t txn_id) : id(txn_id) {}

    txn_id_t id;
    lsn_t prev_lsn = kInvalidLsn;   // LSN of this transaction's latest log record
    TransactionState state = TransactionState::kRunning;

    // True while rollback runs an inverse operation (e.g. Remove to undo an
    // Insert). Index code must not write an OP_END for such an operation:
    // the rollback writes a CLR for it instead, and a CLR is never undone.
    bool compensating = false;
};

}  // namespace minidb
