#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "minidb/buffer_pool_manager.h"
#include "minidb/config.h"
#include "minidb/disk_manager.h"
#include "minidb/log_manager.h"
#include "minidb/log_record.h"
#include "minidb/transaction.h"
#include "minidb/transaction_manager.h"

namespace minidb {

// Undoes ONE log record of `txn` and returns the LSN of the next record of
// that transaction to undo (kInvalidLsn when the transaction is fully undone).
// Shared by runtime rollback (TransactionManager::Abort) and recovery's undo pass.
//
//   kPageWrite : physical undo: write the `before` bytes back, log a kClrPage.
//                Only reached for an operation that never finished (no OP_END),
//                e.g. a split cut short by a crash or an exception.
//   kOpEnd     : logical undo: run the inverse operation (Insert -> Remove,
//                Remove -> Insert) on the tree, then log a kClr whose
//                undo_next skips all of the original operation's records.
//   kClr, kClrPage : already compensations: jump to their undo_next.
//   kBegin     : nothing before it: done.
lsn_t UndoRecord(const LogRecord& record, Transaction* txn, BufferPoolManager* bpm, LogManager* log);


// What recovery did, phase by phase. The crash-test tab of the dashboard
// shows `lines`; tests and benchmarks use the numbers.
struct RecoveryStats {
    lsn_t checkpoint_lsn = kInvalidLsn;   // where analysis and redo started (0 = no checkpoint)
    lsn_t log_end = kInvalidLsn;          // end of the valid log
    bool torn_tail = false;               // bytes after log_end were cut off
    std::uint64_t log_bytes_scanned = 0;
    std::uint64_t records_scanned = 0;
    std::uint64_t redo_applied = 0;       // page records written again
    std::uint64_t redo_skipped = 0;       // page already had the change (page_lsn >= lsn)
    std::uint64_t losers = 0;             // transactions rolled back
    std::uint64_t undo_physical = 0;      // page writes of unfinished operations undone
    std::uint64_t undo_logical = 0;       // finished operations undone by their inverse
    double analysis_ms = 0;
    double redo_ms = 0;
    double undo_ms = 0;
    double total_ms = 0;
    std::vector<std::string> lines;       // human-readable recovery log (capped)
};


// ARIES-style restart recovery, run once when the database opens.
//
//   1. Analysis: scan the log from the last checkpoint to its end. Find the
//      end of the valid log (cut off a torn tail) and the transactions that
//      were still running at the crash (losers).
//   2. Redo: scan again and re-apply every page change whose LSN is newer than
//      the page's page_lsn ("repeat history", losers included).
//   3. Undo: roll back all losers together, newest record first across all
//      of them, logging compensation records so that a crash DURING recovery
//      is recovered correctly too.
//
// Simplification vs. full ARIES: checkpoints are "sharp" (all dirty pages are
// flushed before the checkpoint record), so redo can start at the checkpoint
// and no dirty-page table is needed.
class RecoveryManager {
public:
    RecoveryManager(DiskManager* disk, LogManager* log, BufferPoolManager* bpm, TransactionManager* txns)
        : disk_(disk), log_(log), bpm_(bpm), txns_(txns) {}

    // checkpoint_lsn: from the master record, or kInvalidLsn to scan the whole log.
    RecoveryStats Recover(lsn_t checkpoint_lsn);

private:
    DiskManager* disk_;
    LogManager* log_;
    BufferPoolManager* bpm_;
    TransactionManager* txns_;
};

}  // namespace minidb
