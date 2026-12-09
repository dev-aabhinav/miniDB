#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "minidb/config.h"

namespace minidb {

// What a log record says happened.
//
//   kBegin       transaction started
//   kCommit      transaction committed (forced to disk before Commit returns)
//   kAbort       transaction finished rolling back (all its changes undone)
//   kPageWrite   bytes [offset, offset+len) of a page changed: before and after images.
//                Redo = write `after`. Undo (only for an UNFINISHED operation) = write `before`.
//   kClrPage     compensation for undoing one kPageWrite: redo-only (`after` = the
//                restored bytes), never undone; undo_next skips past what it undid.
//   kOpEnd       a whole index operation (Insert/Remove) finished. Rollback undoes it
//                LOGICALLY (Insert <-> Remove) instead of page by page; undo_next points
//                to the record before the operation's first page write.
//   kClr         compensation for undoing one kOpEnd (the inverse operation finished);
//                no payload of its own, undo_next skips the undone operation.
//   kCheckpoint  all dirty pages were flushed; lists the transactions still running.
enum class LogRecordType : std::uint16_t {
    kInvalid = 0,
    kBegin = 1,
    kCommit = 2,
    kAbort = 3,
    kPageWrite = 4,
    kClrPage = 5,
    kOpEnd = 6,
    kClr = 7,
    kCheckpoint = 8,
};

const char* ToString(LogRecordType type);

// The logical operation an kOpEnd record describes (for logical undo).
enum class OpKind : std::uint8_t {
    kInsert = 1,       // tree:  undo = Remove(key)
    kRemove = 2,       // tree:  undo = Insert(key, value)
    kHeapInsert = 3,   // table heap (M5): undo = free slot `value` of page `op_page`
    kHeapDelete = 4,   // table heap (M5): undo = clear that slot's tombstone
};


// In-memory form of one log record. Only the fields that belong to `type`
// are meaningful; the rest keep their defaults.
struct LogRecord {
    LogRecordType type = LogRecordType::kInvalid;
    lsn_t lsn = kInvalidLsn;          // assigned by LogManager::Append
    lsn_t prev_lsn = kInvalidLsn;     // previous record of the same transaction
    txn_id_t txn_id = kInvalidTxnId;
    std::uint32_t size = 0;           // serialized size in bytes (set by Serialize / Deserialize)

    // kPageWrite, kClrPage
    page_id_t page_id = kInvalidPageId;
    std::uint16_t offset = 0;
    std::vector<char> before;         // kPageWrite only
    std::vector<char> after;

    // kClrPage, kOpEnd, kClr
    lsn_t undo_next = kInvalidLsn;

    // kOpEnd
    OpKind op = OpKind::kInsert;
    page_id_t op_page = kInvalidPageId;   // tree: its header page; heap: the row's page
    std::string key;                      // tree: key bytes (the tree's key size); heap: empty
    std::int64_t value = 0;               // tree: the value; heap: the row's slot

    // kCheckpoint
    std::vector<std::pair<txn_id_t, lsn_t>> active_txns;   // (txn id, its last LSN)
    txn_id_t next_txn_id = kInvalidTxnId;

    // Human-readable one-liner, e.g. "LSN 120 txn 3 PAGE_WRITE page 7 [24, 40)".
    // Used by the recovery log the dashboard shows.
    std::string Describe() const;
};


// On-disk layout of every record:
//
//   offset  size  field
//   0       4     size      total bytes of this record, header included
//   4       4     crc       CRC-32 of the whole record with this field set to 0
//   8       8     lsn       redundant with the position, checked on read
//   16      8     prev_lsn
//   24      8     txn_id
//   32      2     type
//   34      6     reserved (0)
//   40      ...   payload (depends on type)
//
// All integers little-endian (the machines we target are little-endian;
// a portable engine would byte-swap explicitly).
constexpr std::size_t kLogRecordHeaderSize = 40;

// Largest possible record: a kPageWrite of a whole page (header + 8 bytes of
// page id/offset/length + two 4 KB images). The log buffer must hold at least one.
constexpr std::size_t kMaxLogRecordSize = kLogRecordHeaderSize + 8 + 2 * kPageSize;


// Appends the serialized record to `out` and sets record.size.
// record.lsn must already be assigned.
void SerializeLogRecord(LogRecord& record, std::vector<char>* out);

// Decodes one record from `data` (at most `available` bytes).
// Returns nullopt if the bytes are not a complete, valid record: too short,
// size field out of range, bad CRC, or unknown type. Recovery treats the
// first such position as the end of the log (a torn write from a crash).
std::optional<LogRecord> DeserializeLogRecord(const char* data, std::size_t available);

}  // namespace minidb
