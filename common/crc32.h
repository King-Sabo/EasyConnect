#pragma once
#include <cstdint>
#include <cstddef>

// Standard CRC-32 (IEEE 802.3, as in zlib): reflected, polynomial 0xEDB88320,
// init/xorout 0xFFFFFFFF. Check value: crc32("123456789") == 0xCBF43926.
struct Crc32Table {
    uint32_t v[256]{};
    constexpr Crc32Table()
    {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            v[i] = c;
        }
    }
};
inline constexpr Crc32Table kCrc32Table{}; // compile-time: safe to use from any thread

inline uint32_t crc32(const uint8_t *data, size_t len, uint32_t seed = 0)
{
    uint32_t c = seed ^ 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        c = kCrc32Table.v[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}
