#include "digamma/codec/lz/common.hpp"

namespace digamma::codec::lz {

std::size_t encode_uleb128(uint32_t value, std::span<std::byte> out) noexcept {
    const std::size_t needed = uleb128_size(value);
    if (out.size() < needed) {
        return 0;
    }
    std::size_t index = 0;
    while (value >= 0x80) {
        out[index] = static_cast<std::byte>(static_cast<uint8_t>((value & 0x7Fu) | 0x80u));
        value >>= 7;
        ++index;
    }
    out[index] = static_cast<std::byte>(static_cast<uint8_t>(value));
    return index + 1;
}

VarintDecode decode_uleb128(std::span<const std::byte> data, std::size_t& offset) noexcept {
    if (offset > data.size()) {
        return VarintDecode{VarintError::kTruncated, 0, 0};
    }
    uint64_t value = 0;
    const std::size_t start = offset;
    const std::size_t available = data.size() - start;
    for (std::size_t index = 0; index < 5; ++index) {
        if (index >= available) {
            return VarintDecode{VarintError::kTruncated, 0, 0};
        }
        const uint8_t byte = std::to_integer<uint8_t>(data[start + index]);
        value |= static_cast<uint64_t>(byte & 0x7Fu) << (7 * index);
        if ((byte & 0x80u) == 0) {
            if (index > 0 && byte == 0) {
                return VarintDecode{VarintError::kNonCanonical, 0, 0};  // redundant trailing zero
            }
            if (value > 0xFFFFFFFFull) {
                return VarintDecode{VarintError::kOverflow, 0, 0};
            }
            offset = start + index + 1;
            return VarintDecode{VarintError::kNone, static_cast<uint32_t>(value), index + 1};
        }
    }
    return VarintDecode{VarintError::kTooLong, 0, 0};
}

void append_lz_value(std::vector<std::byte>& out, uint32_t value) {
    if (value < 255) {
        out.push_back(static_cast<std::byte>(static_cast<uint8_t>(value)));
        return;
    }
    out.push_back(static_cast<std::byte>(255));
    uint32_t rest = value - 255;
    while (rest >= 0x80) {
        out.push_back(static_cast<std::byte>(static_cast<uint8_t>((rest & 0x7Fu) | 0x80u)));
        rest >>= 7;
    }
    out.push_back(static_cast<std::byte>(static_cast<uint8_t>(rest)));
}

}  // namespace digamma::codec::lz
