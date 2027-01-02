#include "digamma/codec/detail/dglz3/streams.hpp"

#include "digamma/codec/detail/byte_io.hpp"

namespace digamma::codec::dglz3 {

std::vector<std::byte> encode_block_header(const BlockHeader& header) {
    std::vector<std::byte> out(kHeaderSize);
    out[0] = static_cast<std::byte>(header.version);
    out[1] = static_cast<std::byte>(header.flags);
    store_u16_le(out.data() + 2, 0);  // reserved0
    store_u32_le(out.data() + 4, header.uncompressed_size);
    out[8] = static_cast<std::byte>(header.segment_shift);
    out[9] = static_cast<std::byte>(header.stream_mask);
    store_u16_le(out.data() + 10, 0);  // reserved1
    store_u32_le(out.data() + 12, header.num_segments);
    store_u32_le(out.data() + 16, header.dist_extra_size);
    store_u32_le(out.data() + 20, 0);  // reserved2
    return out;
}

std::optional<BlockHeader> decode_block_header(std::span<const std::byte> data) noexcept {
    if (data.size() < kHeaderSize) {
        return std::nullopt;
    }
    const std::uint8_t version = std::to_integer<std::uint8_t>(data[0]);
    const std::uint8_t flags = std::to_integer<std::uint8_t>(data[1]);
    const std::uint16_t reserved0 = load_u16_le(data.data() + 2);
    const std::uint32_t uncompressed_size = load_u32_le(data.data() + 4);
    const std::uint8_t segment_shift = std::to_integer<std::uint8_t>(data[8]);
    const std::uint8_t stream_mask = std::to_integer<std::uint8_t>(data[9]);
    const std::uint16_t reserved1 = load_u16_le(data.data() + 10);
    const std::uint32_t segments = load_u32_le(data.data() + 12);
    const std::uint32_t dist_extra_size = load_u32_le(data.data() + 16);
    const std::uint32_t reserved2 = load_u32_le(data.data() + 20);

    if (version != kFormatVersion) {
        return std::nullopt;
    }
    if ((flags & static_cast<std::uint8_t>(~kHdrKnownFlags)) != 0) {
        return std::nullopt;
    }
    if (reserved0 != 0 || reserved1 != 0 || reserved2 != 0) {
        return std::nullopt;
    }
    if (segment_shift != 0 && segment_shift != 16) {
        return std::nullopt;
    }
    if (segments != num_segments(uncompressed_size, segment_shift)) {
        return std::nullopt;
    }

    BlockHeader header;
    header.version = version;
    header.flags = flags;
    header.uncompressed_size = uncompressed_size;
    header.segment_shift = segment_shift;
    header.stream_mask = stream_mask;
    header.num_segments = segments;
    header.dist_extra_size = dist_extra_size;
    return header;
}

std::uint32_t num_segments(std::uint32_t uncompressed_size, std::uint8_t segment_shift) noexcept {
    if (segment_shift == 0 || segment_shift >= 32) {
        // 0 means one segment; shifts >= 32 are not part of the format and are
        // rejected by the header parser. The guard keeps the shift defined.
        return 1;
    }
    const std::uint64_t segment_size = 1ull << segment_shift;
    const std::uint64_t segments =
        (static_cast<std::uint64_t>(uncompressed_size) + segment_size - 1) / segment_size;
    return segments == 0 ? 1u : static_cast<std::uint32_t>(segments);
}

std::uint32_t segment_of(std::uint32_t position, std::uint8_t segment_shift) noexcept {
    if (segment_shift == 0 || segment_shift >= 32) {
        return 0;
    }
    return position >> segment_shift;
}

}  // namespace digamma::codec::dglz3
