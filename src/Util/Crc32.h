#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace bv::crc32 {

// Immutable table shared by the journal and hash cache, including on first use
// from concurrent workers.
inline constexpr auto table = [] {
    std::array<uint32_t, 256> values{};
    for (uint32_t i = 0; i < values.size(); ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        values[i] = c;
    }
    return values;
}();

inline uint32_t Update(uint32_t crc, const void* data, size_t n) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return crc;
}

} // namespace bv::crc32
