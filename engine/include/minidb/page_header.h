#pragma once

#include <cstddef>
#include <cstring>
#include <type_traits>

#include "minidb/config.h"

namespace minidb {

// The first 8 bytes of EVERY page, whatever kind of page it is.
//
// page_lsn = LSN of the last log record whose change is contained in this
// page. Recovery compares it with a record's LSN to decide whether the
// change is already on the page ("redo only if page_lsn < record lsn"),
// and the buffer pool uses it for the WAL rule ("flush the log up to
// page_lsn before writing the page").
//
// Because it is at a fixed offset in every page, the buffer pool and the
// recovery code can read it without knowing what kind of page it is.
struct PageHeader {
    lsn_t page_lsn;
};

static_assert(sizeof(PageHeader) == 8, "page header must be 8 bytes");
static_assert(std::is_standard_layout_v<PageHeader> && std::is_trivially_copyable_v<PageHeader>);

constexpr std::size_t kPageHeaderSize = sizeof(PageHeader);


// memcpy instead of a cast: the page bytes are a plain char buffer, and
// memcpy is the standard-blessed way to read a typed value out of one.
inline lsn_t GetPageLsn(const char* page_data) {
    lsn_t lsn;
    std::memcpy(&lsn, page_data, sizeof(lsn));
    return lsn;
}

inline void SetPageLsn(char* page_data, lsn_t lsn) {
    std::memcpy(page_data, &lsn, sizeof(lsn));
}

}  // namespace minidb
