#pragma once

// Shared constants and small helpers of the LZ layer (format v1).
//
// The LZ layer is deliberately self-contained: it implements its own
// little-endian accessors and LEB128 codec instead of depending on src/util,
// so it can be built and tested on its own.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace digamma::codec::lz {

// Format constants (v1).
inline constexpr uint32_t kBlockSize = 1u << 22;    // 4 MiB default block
inline constexpr uint32_t kSegmentSize = 1u << 16;  // 64 KiB segment
inline constexpr uint32_t kMinMatch = 3;            // shortest match the decoder accepts
inline constexpr uint32_t kMinMatchEnc = 4;         // shortest match the encoder emits
inline constexpr uint32_t kMaxMatchEnc = 1u << 20;  // 1 MiB longest encoded match
inline constexpr uint32_t kMaxWindow = 1u << 24;    // 16 MiB, fits a 24-bit distance
inline constexpr uint32_t kHashMul = 0x9E3779B1u;   // multiplicative hash constant
inline constexpr uint32_t kNil = 0xFFFFFFFFu;       // empty hash-chain link

// Little-endian loads and stores. They assemble values byte by byte, so they
// are independent of the host endianness and free of undefined behaviour.
[[nodiscard]] constexpr uint16_t load_u16_le(const std::byte* data) noexcept {
    const uint16_t low = std::to_integer<uint16_t>(data[0]);
    const uint16_t high = std::to_integer<uint16_t>(data[1]);
    return static_cast<uint16_t>(low | static_cast<uint16_t>(high << 8));
}

[[nodiscard]] constexpr uint32_t load_u32_le(const std::byte* data) noexcept {
    uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
        value |= static_cast<uint32_t>(std::to_integer<uint8_t>(data[index])) << (8 * index);
    }
    return value;
}

constexpr void store_u16_le(std::byte* out, uint16_t value) noexcept {
    out[0] = static_cast<std::byte>(value & 0xFFu);
    out[1] = static_cast<std::byte>((value >> 8) & 0xFFu);
}

constexpr void store_u32_le(std::byte* out, uint32_t value) noexcept {
    for (int index = 0; index < 4; ++index) {
        out[index] = static_cast<std::byte>((value >> (8 * index)) & 0xFFu);
    }
}

// Canonical unsigned LEB128 for a 32-bit value: at most 5 bytes.
[[nodiscard]] constexpr std::size_t uleb128_size(uint32_t value) noexcept {
    std::size_t size = 1;
    while (value >= 0x80) {
        value >>= 7;
        ++size;
    }
    return size;
}

// Writes value into out. Returns the number of bytes written, or 0 when out
// is too small.
[[nodiscard]] std::size_t encode_uleb128(uint32_t value, std::span<std::byte> out) noexcept;

enum class VarintError {
    kNone,
    kTruncated,     // input ended in the middle of the value
    kTooLong,       // more than 5 bytes
    kNonCanonical,  // redundant trailing zero byte
    kOverflow,      // does not fit into 32 bits
};

struct VarintDecode {
    VarintError error = VarintError::kNone;
    uint32_t value = 0;
    std::size_t size = 0;

    [[nodiscard]] bool ok() const noexcept { return error == VarintError::kNone; }
};

// Decodes one canonical u32 LEB128 starting at offset. On success advances
// offset; on failure offset is left unchanged.
[[nodiscard]] VarintDecode decode_uleb128(std::span<const std::byte> data, std::size_t& offset) noexcept;

// LL/ML value coding: v < 255 is one byte; otherwise 0xFF followed by the
// canonical LEB128 of (v - 255).
[[nodiscard]] constexpr std::size_t lz_value_size(uint32_t value) noexcept {
    return value < 255 ? 1 : 1 + uleb128_size(value - 255);
}

void append_lz_value(std::vector<std::byte>& out, uint32_t value);

}  // namespace digamma::codec::lz
