#include "digamma/codec/detail/lz/header.hpp"

#include "digamma/codec/detail/lz/streams.hpp"
#include "digamma/codec/detail/lz/varint.hpp"

namespace digamma::codec::lz {

uint8_t LzHeader::flags() const noexcept {
    uint8_t value = 0;
    if (window_block) {
        value |= kFlagWindowBlock;
    }
    if (table_per_segment) {
        value |= kFlagTablePerSegment;
    }
    return value;
}

std::vector<std::byte> encode_header(const LzHeader& header) {
    std::vector<std::byte> out(kLzHeaderSize);
    out[0] = static_cast<std::byte>(header.version);
    out[1] = static_cast<std::byte>(header.flags());
    store_u16_le(out.data() + 2, 0);  // reserved
    store_u32_le(out.data() + 4, header.uncompressed_size);
    out[8] = static_cast<std::byte>(header.segment_shift);
    out[9] = static_cast<std::byte>(header.stream_mask);
    store_u16_le(out.data() + 10, 0);  // reserved2
    store_u32_le(out.data() + 12, header.num_segments);
    return out;
}

std::optional<LzHeader> decode_header(std::span<const std::byte> data) noexcept {
    if (data.size() < kLzHeaderSize) {
        return std::nullopt;
    }
    const uint8_t version = std::to_integer<uint8_t>(data[0]);
    const uint8_t flags = std::to_integer<uint8_t>(data[1]);
    const uint16_t reserved = load_u16_le(data.data() + 2);
    const uint32_t uncompressed_size = load_u32_le(data.data() + 4);
    const uint8_t segment_shift = std::to_integer<uint8_t>(data[8]);
    const uint8_t stream_mask = std::to_integer<uint8_t>(data[9]);
    const uint16_t reserved2 = load_u16_le(data.data() + 10);
    const uint32_t segments = load_u32_le(data.data() + 12);

    if (version != kLzVersion) {
        return std::nullopt;
    }
    if ((flags & static_cast<uint8_t>(~kKnownFlags)) != 0) {
        return std::nullopt;
    }
    if (reserved != 0 || reserved2 != 0) {
        return std::nullopt;
    }
    if (segment_shift != 0 && segment_shift != 16) {
        return std::nullopt;
    }
    if ((stream_mask & static_cast<uint8_t>(~kAllStreamsMask)) != 0) {
        return std::nullopt;
    }
    if (segments != num_segments(uncompressed_size, segment_shift)) {
        return std::nullopt;
    }

    LzHeader header;
    header.version = version;
    header.window_block = (flags & kFlagWindowBlock) != 0;
    header.table_per_segment = (flags & kFlagTablePerSegment) != 0;
    header.uncompressed_size = uncompressed_size;
    header.segment_shift = segment_shift;
    header.stream_mask = stream_mask;
    header.num_segments = segments;
    return header;
}

}  // namespace digamma::codec::lz
