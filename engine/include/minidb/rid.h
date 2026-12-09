#pragma once

#include <cstdint>
#include <string>

#include "minidb/config.h"

namespace minidb {

// Record id: where a row lives. (page of the table heap, slot in that page.)
// A row keeps its RID for its whole life (rows never move between pages),
// so indexes can store it as their value.
struct RID {
    page_id_t page_id = kInvalidPageId;
    std::uint16_t slot = 0;

    // Packed into one int64 (an index value): page in the high bits, slot in
    // the low 16. Page ids are >= 0, so packed RIDs are >= 0 and sort by
    // (page, slot).
    std::int64_t Pack() const { return (static_cast<std::int64_t>(page_id) << 16) | slot; }
    static RID Unpack(std::int64_t v) {
        return RID{static_cast<page_id_t>(v >> 16), static_cast<std::uint16_t>(v & 0xFFFF)};
    }

    bool IsValid() const { return page_id != kInvalidPageId; }
    bool operator==(const RID& o) const { return page_id == o.page_id && slot == o.slot; }
    bool operator!=(const RID& o) const { return !(*this == o); }
    bool operator<(const RID& o) const { return Pack() < o.Pack(); }

    std::string ToString() const { return "(" + std::to_string(page_id) + "," + std::to_string(slot) + ")"; }
};

}  // namespace minidb
