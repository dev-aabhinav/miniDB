#pragma once

// Slotted page: how a table heap stores variable-length rows in a 4 KB page (M5).
//
//   0      8  page LSN (every page has it, page_header.h)
//   8      4  page type = 3 (kHeapPageType), so tools can tell it from tree nodes
//   12     4  next page of this heap (kInvalidPageId at the end of the chain)
//   16     2  number of slots
//   18     2  free_end: where the row area starts (rows grow DOWN from 4096)
//   20     4  reserved
//   24    ..  slot array, 4 bytes per slot: u16 offset, u16 length
//   ..         free space
//   free_end .. 4096: rows
//
//   +--------+------------------+-------------------+-------+-------+
//   | header | slot0 slot1 ...  |  -> free space <- | row1  | row0  |
//   +--------+------------------+-------------------+-------+-------+
//
// Why slots: a row is found by its slot number, never by its byte position.
// Rows can then be moved inside the page (compaction) without changing their
// RID, which indexes store.
//
// Each stored row is [deleted_by: u64][row bytes]:
//   deleted_by == 0   live row
//   deleted_by == T   deleted by transaction T (a TOMBSTONE): bytes kept so
//                     that T's rollback can bring the row back at the same RID
// A FREE slot has offset 0 and can be reused by a new row.
//
// Not thread-safe by itself: callers hold the page's latch (TableHeap does).

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string_view>

#include "minidb/config.h"
#include "minidb/page_header.h"

namespace minidb {

constexpr std::int32_t kHeapPageType = 3;   // after NodeType's kLeaf = 1, kInternal = 2

struct SlottedHeader {
    std::int32_t page_type;
    page_id_t next_page;
    std::uint16_t num_slots;
    std::uint16_t free_end;
    std::uint32_t reserved;
};
static_assert(sizeof(SlottedHeader) == 16);

constexpr std::size_t kSlottedPrefixSize = kPageHeaderSize + sizeof(SlottedHeader);   // 24
constexpr std::size_t kSlotSize = 4;
constexpr std::size_t kRowHeaderSize = 8;   // deleted_by

// Largest row (encoded bytes) that fits in an empty page with one slot.
constexpr std::size_t kMaxRowSize = kPageSize - kSlottedPrefixSize - kSlotSize - kRowHeaderSize;   // 4060

class SlottedPage {
public:
    // Views an existing page buffer (does not copy).
    explicit SlottedPage(char* data) : data_(data) {}

    void Init();

    SlottedHeader* Header() { return reinterpret_cast<SlottedHeader*>(data_ + kPageHeaderSize); }
    const SlottedHeader* Header() const { return reinterpret_cast<const SlottedHeader*>(data_ + kPageHeaderSize); }

    std::uint16_t NumSlots() const { return Header()->num_slots; }
    page_id_t NextPage() const { return Header()->next_page; }
    void SetNextPage(page_id_t p) { Header()->next_page = p; }

    enum class SlotState { kFree, kLive, kTombstone };
    SlotState State(std::uint16_t slot) const;
    // Deleting transaction of a tombstone (0 for a live row).
    std::uint64_t DeletedBy(std::uint16_t slot) const;
    // The row bytes of a live row or tombstone (without the deleted_by header).
    std::string_view Row(std::uint16_t slot) const;

    // Bytes available to a new row right now, counting space that compaction
    // would recover but not tombstones.
    std::size_t FreeSpace() const;

    // Stores a row and returns its slot, or -1 if it does not fit even after
    // compaction. Reuses the lowest free slot if there is one.
    int Insert(std::string_view row);

    // Live -> tombstone of `txn` (> 0). False if the slot is not live.
    bool MarkDeleted(std::uint16_t slot, std::uint64_t txn);
    // Tombstone -> live (rollback of a delete). False if not a tombstone.
    bool Unmark(std::uint16_t slot);
    // Any used slot -> free (rollback of an insert, or reclaiming a tombstone).
    // The bytes become garbage until the next compaction.
    void Free(std::uint16_t slot);

    // Frees every tombstone whose deleting transaction `finished` says is
    // done (it committed: a rolled-back delete has already been unmarked).
    // Returns how many were freed.
    int ReclaimTombstones(const std::function<bool(std::uint64_t)>& finished);

    // Moves all rows to the end of the page, removing the gaps left by freed
    // rows. Slot numbers do not change.
    void Compact();

private:
    std::uint16_t SlotOffset(std::uint16_t s) const;
    std::uint16_t SlotLength(std::uint16_t s) const;   // stored length, deleted_by header included
    void SetSlot(std::uint16_t s, std::uint16_t offset, std::uint16_t length);
    std::size_t SlotArrayEnd() const { return kSlottedPrefixSize + NumSlots() * kSlotSize; }

    char* data_;
};

}  // namespace minidb
