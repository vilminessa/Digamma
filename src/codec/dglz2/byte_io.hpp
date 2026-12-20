#pragma once

// Internal little-endian helpers of the DGLZ2 codec, shared by its .cpp files.
// Like the LZ and rANS layers, DGLZ2 does not depend on digamma::util.

#include <cstddef>
#include <cstdint>

namespace digamma::codec::dglz2::detail {

[[nodiscard]] constexpr std::uint16_t load_u16_le(const std::byte* data) noexcept {
    const std::uint16_t low = std::to_integer<std::uint16_t>(data[0]);
    const std::uint16_t high = std::to_integer<std::uint16_t>(data[1]);
    return static_cast<std::uint16_t>(low | static_cast<std::uint16_t>(high << 8));
}

[[nodiscard]] constexpr std::uint32_t load_u32_le(const std::byte* data) noexcept {
    std::uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
        value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(data[index])) << (8 * index);
    }
    return value;
}

constexpr void store_u16_le(std::byte* out, std::uint16_t value) noexcept {
    out[0] = static_cast<std::byte>(value & 0xFFu);
    out[1] = static_cast<std::byte>((value >> 8) & 0xFFu);
}

constexpr void store_u32_le(std::byte* out, std::uint32_t value) noexcept {
    for (int index = 0; index < 4; ++index) {
        out[index] = static_cast<std::byte>((value >> (8 * index)) & 0xFFu);
    }
}

}  // namespace digamma::codec::dglz2::detail
