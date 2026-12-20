#pragma once

// Shared constants and small helpers of the LZ layer (format v1).
//
// Little-endian access lives in the single codec-internal header
// digamma/codec/byte_io.hpp; the LEB128 decoder is a thin u32 wrapper over
// digamma::util.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/byte_io.hpp"

namespace digamma::codec::lz {

// Keep the historical lz::load_* / lz::store_* names working for callers that
// qualify them (tests do); they name the shared codec-internal helpers.
using digamma::codec::load_u16_le;
using digamma::codec::load_u32_le;
using digamma::codec::store_u16_le;
using digamma::codec::store_u32_le;

// Format constants (v1).
inline constexpr uint32_t kBlockSize = 1u << 22;    // 4 MiB default block
inline constexpr uint32_t kSegmentSize = 1u << 16;  // 64 KiB segment
inline constexpr uint32_t kMinMatch = 3;            // shortest match the decoder accepts
inline constexpr uint32_t kMinMatchEnc = 4;         // shortest match the encoder emits
inline constexpr uint32_t kMaxMatchEnc = 1u << 20;  // 1 MiB longest encoded match
inline constexpr uint32_t kMaxWindow = 1u << 24;    // 16 MiB, fits a 24-bit distance
inline constexpr uint32_t kHashMul = 0x9E3779B1u;   // multiplicative hash constant
inline constexpr uint32_t kNil = 0xFFFFFFFFu;       // empty hash-chain link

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
