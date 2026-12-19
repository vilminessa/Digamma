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

std::optional<uint64_t> decode_varint(std::span<const std::byte> data, std::size_t& offset) noexcept {
    uint64_t value = 0;
    for (std::size_t index = 0; index < kMaxVarintBytes; ++index) {
        if (offset + index >= data.size()) {
            return std::nullopt;  // truncated input
        }
        const uint8_t byte = std::to_integer<uint8_t>(data[offset + index]);
        if (index == kMaxVarintBytes - 1 && (byte & 0xFEu) != 0) {
            return std::nullopt;  // 10th byte may only carry bit 63
        }
        value |= static_cast<uint64_t>(byte & 0x7Fu) << (7 * index);
        if ((byte & 0x80u) == 0) {
            offset += index + 1;
            return value;
        }
    }
    return std::nullopt;  // unterminated or longer than 10 bytes
}

std::optional<DecodedVarint> decode_varint(std::span<const std::byte> data) noexcept {
    std::size_t offset = 0;
    const std::optional<uint64_t> value = decode_varint(data, offset);
    if (!value) {
        return std::nullopt;
    }
    return DecodedVarint{*value, offset};
}

}  // namespace digamma::util
