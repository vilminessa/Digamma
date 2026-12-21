#include "digamma/codec/detail/lz/varint.hpp"
#include "digamma/codec/lz/common.hpp"

#include "digamma/util/varint.hpp"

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
    // A u32 never needs more than five bytes. Five continuation bytes mean the
    // value cannot fit; the shared u64 decoder would report this differently.
    if (data.size() - offset >= 5) {
        bool all_continuation = true;
        for (std::size_t index = 0; index < 5; ++index) {
            if ((std::to_integer<uint8_t>(data[offset + index]) & 0x80u) == 0) {
                all_continuation = false;
                break;
            }
        }
        if (all_continuation) {
            return VarintDecode{VarintError::kTooLong, 0, 0};
        }
    }

    const std::size_t start = offset;
    const util::VarintDecode decoded = util::decode_varint_canonical(data, offset);
    switch (decoded.error) {
        case util::VarintError::kNone:
            if (decoded.value > 0xFFFFFFFFull) {
                offset = start;
                return VarintDecode{VarintError::kOverflow, 0, 0};
            }
            return VarintDecode{VarintError::kNone, static_cast<uint32_t>(decoded.value), decoded.size};
        case util::VarintError::kTruncated:
            return VarintDecode{VarintError::kTruncated, 0, 0};
        case util::VarintError::kTooLong:
            return VarintDecode{VarintError::kTooLong, 0, 0};
        case util::VarintError::kNonCanonical:
            return VarintDecode{VarintError::kNonCanonical, 0, 0};
        case util::VarintError::kOverflow:
            return VarintDecode{VarintError::kOverflow, 0, 0};
    }
    return VarintDecode{VarintError::kTruncated, 0, 0};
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
