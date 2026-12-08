#pragma once

#include <cstddef>
#include <cstdint>

namespace minidb {

// Size of one page on disk and in memory. Every layer uses this unit.
constexpr std::size_t kPageSize = 4096;

// A page is identified by its index in the data file.
// Byte offset of page p in the file = p * kPageSize.
using page_id_t = std::int32_t;

constexpr page_id_t kInvalidPageId = -1;

// A frame is one page-sized slot in the buffer pool's memory.
// Frames are numbered 0 .. pool_size - 1 and never change.
// (page = block on disk, frame = slot in RAM that holds one page)
using frame_id_t = std::int32_t;

constexpr frame_id_t kInvalidFrameId = -1;

// Log Sequence Number: the byte offset of a log record in the log file.
// Offsets only grow, so a bigger LSN always means "written later".
// 0 is never a real record (the log file starts with a 16-byte file
// header), so 0 means "no log record", e.g. the LSN of a fresh page.
using lsn_t = std::uint64_t;

constexpr lsn_t kInvalidLsn = 0;

// Transaction id. 0 = "no transaction" (e.g. checkpoint records).
using txn_id_t = std::uint64_t;

constexpr txn_id_t kInvalidTxnId = 0;

}  // namespace minidb
