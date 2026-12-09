#include "minidb/recovery_manager.h"

#include <chrono>
#include <cstring>
#include <map>
#include <queue>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <stdexcept>

#include "minidb/b_plus_tree.h"
#include "minidb/table_heap.h"
#include "minidb/page_header.h"

namespace minidb {

namespace {

using Clock = std::chrono::steady_clock;

double MsSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

constexpr std::size_t kMaxRecoveryLines = 200;

void AddLine(RecoveryStats* stats, const std::string& line) {
    if (stats->lines.size() < kMaxRecoveryLines) {
        stats->lines.push_back(line);
    } else if (stats->lines.size() == kMaxRecoveryLines) {
        stats->lines.push_back("... (further detail lines omitted)");
    }
}

}  // namespace


lsn_t UndoRecord(const LogRecord& record, Transaction* txn, BufferPoolManager* bpm, LogManager* log) {
    switch (record.type) {
        case LogRecordType::kPageWrite: {
            // Physical undo of a change from an operation that never finished.
            // Safe because nothing else can have changed these bytes since: an
            // operation keeps every page it changed write-latched until its
            // OP_END is logged (BPlusTree::RunWrite), so an operation without
            // an OP_END never released them.
            //
            // Raw latch instead of a PageGuard + BeginWrite: that would log an
            // (undoable) kPageWrite; an undo step must be a redo-only kClrPage.
            std::shared_lock<std::shared_mutex> no_checkpoint(bpm->CheckpointLatch());
            bpm->GetDiskManager()->EnsurePage(record.page_id);
            Page* page = bpm->FetchPage(record.page_id);
            page->WLatch();
            std::memcpy(page->GetData() + record.offset, record.before.data(), record.before.size());

            // The compensation record is REDO-ONLY: its "after" is the restored
            // bytes, and undo_next makes any later undo skip what we just undid.
            LogRecord clr;
            clr.type = LogRecordType::kClrPage;
            clr.page_id = record.page_id;
            clr.offset = record.offset;
            clr.after = record.before;
            clr.undo_next = record.prev_lsn;
            lsn_t lsn = log->Append(clr, txn);

            SetPageLsn(page->GetData(), lsn);
            page->WUnlatch();
            bpm->UnpinPage(record.page_id, true);
            return record.prev_lsn;
        }

        case LogRecordType::kOpEnd: {
            if (record.op == OpKind::kHeapInsert || record.op == OpKind::kHeapDelete) {
                // Table heap: undone by RID (TableHeap::UndoOperation writes the CLR).
                TableHeap::UndoOperation(record, txn, bpm, log);
                return record.undo_next;
            }
            // Logical undo: the operation finished, so its pages may have been
            // split or merged by later operations since. Undo by meaning, not
            // by bytes. The inverse operation's own page writes are logged
            // normally (kPageWrite), so a crash in the middle of it is undone
            // physically and then this OP_END is undone again.
            //
            // The CLR that closes the inverse operation is written BY the tree
            // (BPlusTree::LogOperationEnd, while it still holds its latches),
            // for the same reason the OP_END is: see RunWrite.
            txn->compensating = true;
            txn->compensation_undo_next = record.undo_next;
            bool changed = false;
            try {
                BPlusTree tree(bpm, record.op_page);
                if (record.op == OpKind::kInsert) {
                    changed = tree.Remove(record.key, txn);
                } else {
                    changed = tree.Insert(record.key, record.value, txn);
                }
            } catch (...) {
                txn->compensating = false;
                throw;
            }
            txn->compensating = false;

            if (!changed) {
                // The inverse found nothing to do (possible only without
                // isolation, before M4). Still close the step with a CLR so it
                // is never attempted again. No page changed, so no latch needed.
                LogRecord clr;
                clr.type = LogRecordType::kClr;
                clr.undo_next = record.undo_next;
                log->Append(clr, txn);
            }
            return record.undo_next;
        }

        case LogRecordType::kClr:
        case LogRecordType::kClrPage:
            // Compensations are never undone. Continue where they point.
            return record.undo_next;

        case LogRecordType::kBegin:
            return kInvalidLsn;

        default:
            return record.prev_lsn;
    }
}


RecoveryStats RecoveryManager::Recover(lsn_t checkpoint_lsn) {
    RecoveryStats stats;
    auto start_all = Clock::now();

    // ------------------------------------------------------------------
    // 1. ANALYSIS
    // ------------------------------------------------------------------
    auto start = Clock::now();

    std::map<txn_id_t, lsn_t> active;   // running transaction -> its last LSN
    txn_id_t max_txn_id = 0;
    lsn_t scan_from = log_->FirstLsn();

    if (checkpoint_lsn != kInvalidLsn) {
        std::optional<LogRecord> ckpt = log_->ReadRecord(checkpoint_lsn);
        if (ckpt && ckpt->type == LogRecordType::kCheckpoint) {
            stats.checkpoint_lsn = checkpoint_lsn;
            scan_from = checkpoint_lsn;
            for (const auto& [id, last] : ckpt->active_txns) {
                active[id] = last;
            }
            if (ckpt->next_txn_id > 0) {
                max_txn_id = ckpt->next_txn_id - 1;
            }
        } else {
            // A master record that points at nothing valid: fall back to a full
            // scan from the log's first record. Always safe: the log's head is
            // only ever cut at a checkpoint where nothing before it was needed
            // (M9), and that checkpoint is then the first record.
            AddLine(&stats, "analysis: master record points to LSN " + std::to_string(checkpoint_lsn) +
                                " but no checkpoint is there; scanning the whole log");
        }
    }

    lsn_t lsn = scan_from;
    while (true) {
        std::optional<LogRecord> record = log_->ReadRecord(lsn);
        if (!record) {
            break;   // end of the log, or the first torn/corrupt record
        }
        ++stats.records_scanned;

        if (record->txn_id != kInvalidTxnId) {
            active[record->txn_id] = record->lsn;
            if (record->txn_id > max_txn_id) max_txn_id = record->txn_id;
        }
        if (record->type == LogRecordType::kCommit || record->type == LogRecordType::kAbort) {
            active.erase(record->txn_id);
        }
        // Transaction ids must never be reused (tombstones on pages carry them).
        // After a truncation the log may hold no record of the highest id ever
        // used, but every checkpoint record carries the next id.
        if (record->type == LogRecordType::kCheckpoint && record->next_txn_id > 0 &&
            record->next_txn_id - 1 > max_txn_id) {
            max_txn_id = record->next_txn_id - 1;
        }
        lsn += record->size;
    }

    stats.log_end = lsn;
    stats.log_bytes_scanned = lsn - scan_from;
    if (lsn < log_->NextLsn()) {
        stats.torn_tail = true;
        AddLine(&stats, "analysis: " + std::to_string(log_->NextLsn() - lsn) +
                            " bytes after LSN " + std::to_string(lsn) + " are not a valid record (torn tail): cut off");
        log_->TruncateTo(lsn);
    }

    stats.losers = active.size();
    {
        std::ostringstream s;
        s << "analysis: scanned " << stats.records_scanned << " records (" << stats.log_bytes_scanned
          << " bytes) from LSN " << scan_from << (stats.checkpoint_lsn ? " (checkpoint)" : " (start of log)")
          << "; " << stats.losers << " unfinished transaction(s)";
        for (const auto& [id, last] : active) s << " [txn " << id << " last LSN " << last << "]";
        AddLine(&stats, s.str());
    }
    stats.analysis_ms = MsSince(start);

    // ------------------------------------------------------------------
    // 2. REDO: repeat history (winners AND losers)
    // ------------------------------------------------------------------
    start = Clock::now();
    lsn = scan_from;
    while (lsn < stats.log_end) {
        std::optional<LogRecord> record = log_->ReadRecord(lsn);
        if (!record) {
            throw std::runtime_error("recovery: log record vanished at LSN " + std::to_string(lsn));
        }

        if (record->type == LogRecordType::kPageWrite || record->type == LogRecordType::kClrPage) {
            disk_->EnsurePage(record->page_id);
            Page* page = bpm_->FetchPage(record->page_id);

            // Idempotence: if the page already contains this change (it was
            // written to disk after the change), do nothing. That makes redo
            // safe to run any number of times, e.g. after a crash during recovery.
            if (GetPageLsn(page->GetData()) < record->lsn) {
                std::memcpy(page->GetData() + record->offset, record->after.data(), record->after.size());
                SetPageLsn(page->GetData(), record->lsn);
                bpm_->UnpinPage(record->page_id, true);
                ++stats.redo_applied;
            } else {
                bpm_->UnpinPage(record->page_id, false);
                ++stats.redo_skipped;
            }
        }
        lsn += record->size;
    }
    AddLine(&stats, "redo: re-applied " + std::to_string(stats.redo_applied) + " page change(s), skipped " +
                        std::to_string(stats.redo_skipped) + " already on disk");
    stats.redo_ms = MsSince(start);

    // ------------------------------------------------------------------
    // 3. UNDO: roll back losers, newest record first across all of them
    // ------------------------------------------------------------------
    start = Clock::now();
    txns_->SetNextTxnId(max_txn_id + 1);

    // 3a. UNFINISHED OPERATIONS FIRST, physically. A loser's newest records
    //     may be the page writes of an operation that never reached its OP_END
    //     (cut by the crash). Physical undo restores before-images, which is
    //     only safe while no one else has changed those pages since. In
    //     normal running nobody did (the operation held their latches until
    //     the crash). But recovery's own LOGICAL undos (3b) are new operations
    //     that can touch any page, e.g. a Remove that merges with a neighbour.
    //     So every unfinished operation of every loser is put back first,
    //     while its pages are still exactly as it left them; only then does
    //     logical undo start.
    //     (Before this, both kinds ran in one newest-first pass: another
    //     loser's later, finished operation was undone logically first, and
    //     then the physical undo overwrote its changes. Found by the 4-thread
    //     crash test; see RecoveryTest.UnfinishedOperationsAreUndoneBeforeLogicalUndo.)
    std::priority_queue<std::pair<lsn_t, Transaction*>> tails;
    for (const auto& [id, last] : active) {
        Transaction* txn = txns_->Adopt(id, last);
        tails.push({last, txn});
    }
    // Max-heap of (next LSN to undo, transaction) for 3b.
    std::priority_queue<std::pair<lsn_t, Transaction*>> todo;
    while (!tails.empty()) {
        auto [next, txn] = tails.top();
        tails.pop();
        std::optional<LogRecord> record;
        if (next != kInvalidLsn) {
            record = log_->ReadRecord(next);
            if (!record) {
                throw std::runtime_error("recovery: undo cannot read LSN " + std::to_string(next));
            }
        }
        if (record && record->type == LogRecordType::kPageWrite) {
            ++stats.undo_physical;
            AddLine(&stats, "undo (physical, unfinished operation): " + record->Describe());
            tails.push({UndoRecord(*record, txn, bpm_, log_), txn});
        } else if (record && record->type == LogRecordType::kClrPage) {
            // Part of an earlier, interrupted physical undo: continue past it.
            tails.push({record->undo_next, txn});
        } else {
            todo.push({next, txn});   // the tail is done: the rest is logical
        }
    }

    // 3b. Everything else, newest record first across all losers.
    while (!todo.empty()) {
        auto [next, txn] = todo.top();
        todo.pop();

        if (next == kInvalidLsn) {
            // Copy the id first: FinishRollback destroys the Transaction.
            txn_id_t id = txn->id;
            txns_->FinishRollback(txn);
            AddLine(&stats, "undo: txn " + std::to_string(id) + " rolled back, ABORT written");
            continue;
        }

        std::optional<LogRecord> record = log_->ReadRecord(next);
        if (!record) {
            throw std::runtime_error("recovery: undo cannot read LSN " + std::to_string(next));
        }
        if (record->type == LogRecordType::kPageWrite) {
            ++stats.undo_physical;
            AddLine(&stats, "undo (physical): " + record->Describe());
        } else if (record->type == LogRecordType::kOpEnd) {
            ++stats.undo_logical;
            AddLine(&stats, "undo (logical): " + record->Describe());
        }
        // Note: FinishRollback may destroy the Transaction, so `txn` is
        // re-pushed only while it still has work.
        lsn_t after = UndoRecord(*record, txn, bpm_, log_);
        todo.push({after, txn});
    }

    // Make the compensation and ABORT records durable before new work starts.
    log_->FlushAll();
    stats.undo_ms = MsSince(start);
    stats.total_ms = MsSince(start_all);

    {
        std::ostringstream s;
        s.precision(3);
        s << std::fixed << "recovery done in " << stats.total_ms << " ms (analysis " << stats.analysis_ms
          << ", redo " << stats.redo_ms << ", undo " << stats.undo_ms << ")";
        AddLine(&stats, s.str());
    }
    return stats;
}

}  // namespace minidb
