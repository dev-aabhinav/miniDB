#include "minidb/transaction_manager.h"

#include <stdexcept>

#include "minidb/log_record.h"
#include "minidb/recovery_manager.h"

namespace minidb {

Transaction* TransactionManager::Begin(IsolationLevel isolation) {
    Transaction* raw;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto txn = std::make_unique<Transaction>(next_txn_id_++, isolation);
        raw = txn.get();
        active_[raw->id] = std::move(txn);
    }
    // No BEGIN record yet (M9): the log manager writes it just before the
    // transaction's first real record. A transaction that never writes (a
    // SELECT) leaves no trace in the log at all.
    return raw;
}


void TransactionManager::Commit(Transaction* txn) {
    // A read-only transaction wrote no log records: there is nothing to make
    // durable and nothing recovery could redo or undo, so no COMMIT record
    // and no fsync (before M9 every SELECT paid one). Its locks are released
    // like any other's. Whatever it read was committed durably: strict 2PL
    // keeps a writer's X locks until AFTER its commit fsync.
    if (txn->prev_lsn.load() != kInvalidLsn) {
        LogRecord record;
        record.type = LogRecordType::kCommit;
        lsn_t lsn = log_->Append(record, txn);

        // The commit point. Before this fsync returns, a crash rolls the
        // transaction back; after it, a crash must preserve it. The data pages
        // themselves can be written much later (no-force): redo will repeat them.
        log_->FlushUntil(lsn);
    }

    if (locks_ != nullptr) {
        locks_->ReleaseAll(txn);
    }
    if (events_ != nullptr) events_->Publish(EventType::kTxnCommit, static_cast<std::int64_t>(txn->id));
    txn->state = TransactionState::kCommitted;
    std::lock_guard<std::mutex> lock(mu_);
    active_.erase(txn->id);   // destroys *txn
}


void TransactionManager::Abort(Transaction* txn) {
    // Walk this transaction's records newest -> oldest via prev_lsn / undo_next.
    lsn_t next = txn->prev_lsn;
    while (next != kInvalidLsn) {
        std::optional<LogRecord> record = log_->ReadRecord(next);
        if (!record) {
            throw std::runtime_error("rollback: missing log record at LSN " + std::to_string(next));
        }
        next = UndoRecord(*record, txn, bpm_, log_);
    }
    FinishRollback(txn);
}


void TransactionManager::FinishRollback(Transaction* txn) {
    // Nothing in the log (read-only, or failed before its first write): no
    // ABORT record needed either.
    if (txn->prev_lsn.load() != kInvalidLsn) {
        LogRecord record;
        record.type = LogRecordType::kAbort;
        log_->Append(record, txn);
    }
    // Not forced: if this ABORT is lost in a crash, recovery simply sees an
    // unfinished rollback and completes it (the CLRs make that cheap).

    if (locks_ != nullptr) {
        locks_->ReleaseAll(txn);
    }
    if (events_ != nullptr) events_->Publish(EventType::kTxnAbort, static_cast<std::int64_t>(txn->id));
    txn->state = TransactionState::kAborted;
    std::lock_guard<std::mutex> lock(mu_);
    active_.erase(txn->id);
}


std::vector<std::pair<txn_id_t, lsn_t>> TransactionManager::ActiveTransactions() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<std::pair<txn_id_t, lsn_t>> out;
    for (const auto& [id, txn] : active_) {
        // Not listed: transactions whose COMMIT/ABORT is already in the log,
        // and transactions with no records at all (read-only so far: there is
        // nothing of theirs to undo). Their first record, if any, comes after
        // the checkpoint record, because both are appended under the log's
        // mutex and the list is taken inside it.
        if (!txn->end_logged.load() && txn->prev_lsn.load() != kInvalidLsn) {
            out.emplace_back(id, txn->prev_lsn.load());
        }
    }
    return out;
}


Transaction* TransactionManager::Adopt(txn_id_t id, lsn_t last_lsn) {
    std::lock_guard<std::mutex> lock(mu_);
    auto txn = std::make_unique<Transaction>(id);
    txn->prev_lsn = last_lsn;
    Transaction* raw = txn.get();
    active_[id] = std::move(txn);
    if (id >= next_txn_id_) {
        next_txn_id_ = id + 1;
    }
    return raw;
}

}  // namespace minidb
