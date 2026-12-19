#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace digamma::util {

// A u64 needs at most 10 LEB128 bytes (9 * 7 bits plus one final bit).
inline constexpr std::size_t kMaxVarintBytes = 10;

// Number of bytes encode_varint() produces for value.
[[nodiscard]] constexpr std::size_t varint_size(uint64_t value) noexcept {
    std::size_t size = 1;
    while (value >= 0x80) {
        value >>= 7;
        ++size;
    }
    return size;
}

// Writes value as an unsigned LEB128 varint into out.
// Returns the number of bytes written, or 0 when out is too small.
[[nodiscard]] std::size_t encode_varint(uint64_t value, std::span<std::byte> out) noexcept;

struct DecodedVarint {
    uint64_t value = 0;
    std::size_t size = 0;
};

// Decodes one LEB128 u64 starting at offset. On success advances offset.
// Returns nullopt for truncated input, more than 10 bytes, or a value that
// does not fit into u64.
[[nodiscard]] std::optional<uint64_t> decode_varint(std::span<const std::byte> data, std::size_t& offset) noexcept;

// Decodes one LEB128 u64 from the start of data.
[[nodiscard]] std::optional<DecodedVarint> decode_varint(std::span<const std::byte> data) noexcept;

// Zigzag maps signed values to unsigned so that small magnitudes stay small.
[[nodiscard]] constexpr uint64_t zigzag_encode(int64_t value) noexcept {
    const uint64_t bits = static_cast<uint64_t>(value);
    return (bits << 1) ^ (0 - (bits >> 63));
}

[[nodiscard]] constexpr int64_t zigzag_decode(uint64_t value) noexcept {
    return static_cast<int64_t>((value >> 1) ^ (0 - (value & 1)));
}

}  // namespace digamma::util
