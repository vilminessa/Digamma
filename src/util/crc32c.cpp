#include "digamma/util/crc32c.hpp"

#include <array>
#include <cstring>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(__x86_64__))
#include <nmmintrin.h>
#define DIGAMMA_CRC32C_HARDWARE 1
#else
#define DIGAMMA_CRC32C_HARDWARE 0
#endif

namespace digamma::util {
namespace {

// Software lookup table for the reflected Castagnoli polynomial.
constexpr std::array<uint32_t, 256> make_crc32c_table() noexcept {
    std::array<uint32_t, 256> table{};
    for (uint32_t index = 0; index < 256; ++index) {
        uint32_t crc = index;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 1u) != 0 ? (crc >> 1) ^ 0x82F63B78u : crc >> 1;
        }
        table[index] = crc;
    }
    return table;
}

constexpr std::array<uint32_t, 256> kCrc32cTable = make_crc32c_table();

// Updates a raw (non-inverted) CRC state with data.
uint32_t crc32c_software(std::span<const std::byte> data, uint32_t crc) noexcept {
    for (const std::byte byte : data) {
        crc = kCrc32cTable[(crc ^ std::to_integer<uint8_t>(byte)) & 0xFFu] ^ (crc >> 8);
    }
    return crc;
}

#if DIGAMMA_CRC32C_HARDWARE
// SSE4.2 CRC32C instruction: same update function as the table version.
uint32_t crc32c_hardware(std::span<const std::byte> data, uint32_t crc) noexcept {
    const std::byte* cursor = data.data();
    std::size_t size = data.size();

    uint64_t wide = crc;
    while (size >= 8) {
        uint64_t chunk = 0;
        std::memcpy(&chunk, cursor, sizeof(chunk));
        wide = _mm_crc32_u64(wide, chunk);
        cursor += 8;
        size -= 8;
    }

    uint32_t narrow = static_cast<uint32_t>(wide);
    while (size > 0) {
        narrow = _mm_crc32_u8(narrow, std::to_integer<uint8_t>(*cursor));
        ++cursor;
        --size;
    }
    return narrow;
}
#endif

}  // namespace

uint32_t crc32c(std::span<const std::byte> data, uint32_t seed) noexcept {
    const uint32_t crc = ~seed;
#if DIGAMMA_CRC32C_HARDWARE
    return ~crc32c_hardware(data, crc);
#else
    return ~crc32c_software(data, crc);
#endif
}

}  // namespace digamma::util
