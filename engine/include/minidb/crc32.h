#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace minidb {

// CRC-32 (the IEEE / zlib polynomial), used to detect damaged or half-written
// log records. A crash in the middle of an append leaves a "torn" record at
// the end of the log; its stored CRC will not match its bytes, so recovery
// knows where the valid log ends.
//
// Table-driven: one 256-entry lookup table, built at COMPILE time by a
// constexpr function, so there is no start-up cost and no global
// initialisation order to worry about.

namespace detail {

constexpr std::array<std::uint32_t, 256> MakeCrc32Table() {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t c = i;
        for (int bit = 0; bit < 8; ++bit) {
            // 0xEDB88320 is the reversed form of the IEEE polynomial 0x04C11DB7.
            c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        table[i] = c;
    }
    return table;
}

inline constexpr std::array<std::uint32_t, 256> kCrc32Table = MakeCrc32Table();

}  // namespace detail


// CRC of `len` bytes. Standard check value: Crc32("123456789", 9) == 0xCBF43926.
inline std::uint32_t Crc32(const void* data, std::size_t len) {
    const auto* p = static_cast<const unsigned char*>(data);
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < len; ++i) {
        crc = detail::kCrc32Table[(crc ^ p[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

}  // namespace minidb
