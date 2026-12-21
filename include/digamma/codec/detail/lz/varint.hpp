#pragma once

// Internal helpers of the LZ layer: the little-endian accessors (re-exported
// from the codec detail byte I/O) and the LEB128 / LL-ML value coding.
//
// Not part of the public API: digamma/codec/lz/common.hpp keeps only the
// constants. The names stay in namespace digamma::codec::lz so the LZ sources
// read the same as before.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/detail/byte_io.hpp"

namespace digamma::codec::lz {

using digamma::codec::load_u16_le;
using digamma::codec::load_u32_le;
using digamma::codec::store_u16_le;
using digamma::codec::store_u32_le;

// Canonical unsigned LEB128 for a 32-bit value: at most 5 bytes.
[[nodiscard]] constexpr std::size_t uleb128_size(std::uint32_t value) noexcept {
    std::size_t size = 1;
    while (value >= 0x80) {
        value >>= 7;
        ++size;
    }
    return size;
}

// Writes value into out. Returns the number of bytes written, or 0 when out
// is too small.
[[nodiscard]] std::size_t encode_uleb128(std::uint32_t value, std::span<std::byte> out) noexcept;

enum class VarintError {
    kNone,
    kTruncated,     // input ended in the middle of the value
    kTooLong,       // more than 5 bytes
    kNonCanonical,  // redundant trailing zero byte
    kOverflow,      // does not fit into 32 bits
};

struct VarintDecode {
    VarintError error = VarintError::kNone;
    std::uint32_t value = 0;
    std::size_t size = 0;

    [[nodiscard]] bool ok() const noexcept {
        return error == VarintError::kNone;
    }
};

// Decodes one canonical u32 LEB128 starting at offset. On success advances
// offset; on failure offset is left unchanged.
[[nodiscard]] VarintDecode decode_uleb128(std::span<const std::byte> data, std::size_t& offset) noexcept;

// LL/ML value coding: v < 255 is one byte; otherwise 0xFF followed by the
// canonical LEB128 of (v - 255).
[[nodiscard]] constexpr std::size_t lz_value_size(std::uint32_t value) noexcept {
    return value < 255 ? 1 : 1 + uleb128_size(value - 255);
}

void append_lz_value(std::vector<std::byte>& out, std::uint32_t value);

}  // namespace digamma::codec::lz
