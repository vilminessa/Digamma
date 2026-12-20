#include "digamma/util/varint.hpp"

namespace digamma::util {

std::size_t encode_varint(uint64_t value, std::span<std::byte> out) noexcept {
    const std::size_t needed = varint_size(value);
    if (out.size() < needed) {
        return 0;
    }
    std::size_t index = 0;
    while (value >= 0x80) {
        out[index] = static_cast<std::byte>((value & 0x7F) | 0x80);
        value >>= 7;
        ++index;
    }
    out[index] = static_cast<std::byte>(value);
    return index + 1;
}

VarintDecode decode_varint_canonical(std::span<const std::byte> data, std::size_t& offset) noexcept {
    if (offset > data.size()) {
        return VarintDecode{VarintError::kTruncated, 0, 0};
    }
    const std::size_t available = data.size() - offset;
    uint64_t value = 0;
    for (std::size_t index = 0; index < kMaxVarintBytes; ++index) {
        if (index >= available) {
            return VarintDecode{VarintError::kTruncated, 0, 0};
        }
        const uint8_t byte = std::to_integer<uint8_t>(data[offset + index]);
        if (index == kMaxVarintBytes - 1) {
            if ((byte & 0x80u) != 0) {
                return VarintDecode{VarintError::kTooLong, 0, 0};  // an 11th byte would be needed
            }
            if ((byte & 0x7Eu) != 0) {
                return VarintDecode{VarintError::kOverflow, 0, 0};  // bits above bit 63
            }
        }
        value |= static_cast<uint64_t>(byte & 0x7Fu) << (7 * index);
        if ((byte & 0x80u) == 0) {
            if (index > 0 && byte == 0) {
                return VarintDecode{VarintError::kNonCanonical, 0, 0};  // redundant trailing zero
            }
            offset += index + 1;
            return VarintDecode{VarintError::kNone, value, index + 1};
        }
    }
    return VarintDecode{VarintError::kTooLong, 0, 0};  // unreachable: the 10th byte is handled above
}

std::optional<uint64_t> decode_varint(std::span<const std::byte> data, std::size_t& offset) noexcept {
    const VarintDecode decoded = decode_varint_canonical(data, offset);
    if (!decoded.ok()) {
        return std::nullopt;
    }
    return decoded.value;
}

std::optional<DecodedVarint> decode_varint(std::span<const std::byte> data) noexcept {
    std::size_t offset = 0;
    const VarintDecode decoded = decode_varint_canonical(data, offset);
    if (!decoded.ok()) {
        return std::nullopt;
    }
    return DecodedVarint{decoded.value, decoded.size};
}

}  // namespace digamma::util
