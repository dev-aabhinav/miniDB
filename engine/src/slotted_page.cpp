#include "minidb/slotted_page.h"

#include <algorithm>
#include <vector>

namespace minidb {

void SlottedPage::Init() {
    SlottedHeader* h = Header();
    h->page_type = kHeapPageType;
    h->next_page = kInvalidPageId;
    h->num_slots = 0;
    h->free_end = static_cast<std::uint16_t>(kPageSize);   // 4096 fits in u16
    h->reserved = 0;
}


std::uint16_t SlottedPage::SlotOffset(std::uint16_t s) const {
    std::uint16_t v;
    std::memcpy(&v, data_ + kSlottedPrefixSize + s * kSlotSize, 2);
    return v;
}

std::uint16_t SlottedPage::SlotLength(std::uint16_t s) const {
    std::uint16_t v;
    std::memcpy(&v, data_ + kSlottedPrefixSize + s * kSlotSize + 2, 2);
    return v;
}

void SlottedPage::SetSlot(std::uint16_t s, std::uint16_t offset, std::uint16_t length) {
    std::memcpy(data_ + kSlottedPrefixSize + s * kSlotSize, &offset, 2);
    std::memcpy(data_ + kSlottedPrefixSize + s * kSlotSize + 2, &length, 2);
}


SlottedPage::SlotState SlottedPage::State(std::uint16_t slot) const {
    if (slot >= NumSlots() || SlotOffset(slot) == 0) {
        return SlotState::kFree;
    }
    return DeletedBy(slot) == 0 ? SlotState::kLive : SlotState::kTombstone;
}


std::uint64_t SlottedPage::DeletedBy(std::uint16_t slot) const {
    std::uint64_t v;
    std::memcpy(&v, data_ + SlotOffset(slot), sizeof(v));
    return v;
}


std::string_view SlottedPage::Row(std::uint16_t slot) const {
    return std::string_view(data_ + SlotOffset(slot) + kRowHeaderSize, SlotLength(slot) - kRowHeaderSize);
}


std::size_t SlottedPage::FreeSpace() const {
    // Everything that is neither header, slot array nor a used row.
    std::size_t used = 0;
    for (std::uint16_t s = 0; s < NumSlots(); ++s) {
        if (SlotOffset(s) != 0) used += SlotLength(s);
    }
    return kPageSize - SlotArrayEnd() - used;
}


int SlottedPage::Insert(std::string_view row) {
    std::size_t need = kRowHeaderSize + row.size();
    if (row.size() > kMaxRowSize) {
        return -1;
    }

    // A free slot to reuse, or a new one (which costs 4 more bytes).
    auto first_free_slot = [this]() {
        for (std::uint16_t s = 0; s < NumSlots(); ++s) {
            if (SlotOffset(s) == 0) return static_cast<int>(s);
        }
        return -1;
    };
    int slot = first_free_slot();
    std::size_t slot_cost = (slot == -1) ? kSlotSize : 0;

    if (FreeSpace() < need + slot_cost) {
        return -1;
    }
    // Enough space in total; is it in one piece between slots and rows?
    if (Header()->free_end - SlotArrayEnd() < need + slot_cost) {
        // Compaction may drop trailing free slots, possibly the one just
        // chosen: choose again. It only ever gains space (4 bytes per dropped
        // slot, at least what a new slot costs), so the row still fits.
        Compact();
        slot = first_free_slot();
    }

    if (slot == -1) {
        slot = Header()->num_slots++;
    }
    std::uint16_t offset = static_cast<std::uint16_t>(Header()->free_end - need);
    std::uint64_t live = 0;
    std::memcpy(data_ + offset, &live, sizeof(live));
    std::memcpy(data_ + offset + kRowHeaderSize, row.data(), row.size());
    Header()->free_end = offset;
    SetSlot(static_cast<std::uint16_t>(slot), offset, static_cast<std::uint16_t>(need));
    return slot;
}


bool SlottedPage::MarkDeleted(std::uint16_t slot, std::uint64_t txn) {
    if (State(slot) != SlotState::kLive) {
        return false;
    }
    std::memcpy(data_ + SlotOffset(slot), &txn, sizeof(txn));
    return true;
}


bool SlottedPage::Unmark(std::uint16_t slot) {
    if (State(slot) != SlotState::kTombstone) {
        return false;
    }
    std::uint64_t live = 0;
    std::memcpy(data_ + SlotOffset(slot), &live, sizeof(live));
    return true;
}


void SlottedPage::Free(std::uint16_t slot) {
    if (slot < NumSlots()) {
        SetSlot(slot, 0, 0);
    }
}


int SlottedPage::ReclaimTombstones(const std::function<bool(std::uint64_t)>& finished) {
    int freed = 0;
    for (std::uint16_t s = 0; s < NumSlots(); ++s) {
        if (State(s) == SlotState::kTombstone && finished(DeletedBy(s))) {
            Free(s);
            ++freed;
        }
    }
    return freed;
}


void SlottedPage::Compact() {
    // Copy every used row out, then write them back packed against the end.
    struct Saved {
        std::uint16_t slot;
        std::vector<char> bytes;
    };
    std::vector<Saved> rows;
    for (std::uint16_t s = 0; s < NumSlots(); ++s) {
        if (SlotOffset(s) != 0) {
            const char* p = data_ + SlotOffset(s);
            rows.push_back({s, std::vector<char>(p, p + SlotLength(s))});
        }
    }
    // Trailing free slots are dropped: no RID can point at them (a slot is
    // free only if its row was rolled back or its deletion committed).
    while (Header()->num_slots > 0 && SlotOffset(static_cast<std::uint16_t>(Header()->num_slots - 1)) == 0) {
        --Header()->num_slots;
    }
    std::uint16_t end = static_cast<std::uint16_t>(kPageSize);
    for (const Saved& r : rows) {
        end = static_cast<std::uint16_t>(end - r.bytes.size());
        std::memcpy(data_ + end, r.bytes.data(), r.bytes.size());
        SetSlot(r.slot, end, static_cast<std::uint16_t>(r.bytes.size()));
    }
    // The old gap bytes are left as they are (garbage nobody points at). Zero
    // them so a page's bytes depend only on its rows: smaller log records.
    std::memset(data_ + SlotArrayEnd(), 0, end - SlotArrayEnd());
    Header()->free_end = end;
}

}  // namespace minidb
