#include "digamma/format/chunk.hpp"

#include <algorithm>
#include <array>

#include "digamma/format/serialize.hpp"
#include "digamma/util/byte_io.hpp"
#include "digamma/util/crc32c.hpp"

namespace digamma::format {

FormatError encode_chunk_header(const ChunkHeader& header, std::span<std::byte, kChunkHeaderSize> out) noexcept {
    for (std::size_t index = 0; index < out.size(); ++index) {
        out[index] = std::byte{0};
    }
    util::store_u32_le(out.data() + 0x00, header.type);
    util::store_u16_le(out.data() + 0x04, header.version);
    util::store_u16_le(out.data() + 0x06, header.flags);
    util::store_u64_le(out.data() + 0x08, header.payload_size);
    util::store_u64_le(out.data() + 0x10, header.stored_size);
    util::store_u32_le(out.data() + 0x18, header.crc32c);
    // 0x1C reserved u32, already zero.
    return FormatError::kOk;
}

Result<ChunkHeader> decode_chunk_header(std::span<const std::byte, kChunkHeaderSize> in) noexcept {
    ChunkHeader header;
    header.type = util::load_u32_le(in.data() + 0x00);
    header.version = util::load_u16_le(in.data() + 0x04);
    header.flags = util::load_u16_le(in.data() + 0x06);
    header.payload_size = util::load_u64_le(in.data() + 0x08);
    header.stored_size = util::load_u64_le(in.data() + 0x10);
    header.crc32c = util::load_u32_le(in.data() + 0x18);

    if (util::load_u32_le(in.data() + 0x1C) != 0) {
        return FormatError::kBadReserved;
    }
    return header;
}

Result<ChunkView> read_chunk(std::span<const std::byte> archive, uint64_t offset,
                             bool allow_compression) noexcept {
    if (offset > archive.size() || archive.size() - offset < kChunkHeaderSize) {
        return FormatError::kTruncated;
    }

    const auto header_span = std::span<const std::byte, kChunkHeaderSize>(
        archive.data() + offset, kChunkHeaderSize);
    const Result<ChunkHeader> decoded = decode_chunk_header(header_span);
    if (!decoded.ok()) {
        return decoded.error();
    }
    const ChunkHeader header = decoded.value();

    // Only class bytes 0x00 (ancillary) and 0x80 (critical) exist.
    if (!is_valid_chunk_class(header.type)) {
        return FormatError::kBadChunkClass;
    }
    if (is_critical_chunk(header.type) && (header.flags & ~kChfKnownMask) != 0) {
        return FormatError::kUnknownChunkFlags;
    }

    const uint64_t payload_start = offset + kChunkHeaderSize;
    if (header.stored_size > archive.size() - payload_start) {
        return FormatError::kTruncated;
    }
    const std::span<const std::byte> stored =
        archive.subspan(static_cast<std::size_t>(payload_start), static_cast<std::size_t>(header.stored_size));

    if (util::crc32c(stored) != header.crc32c) {
        return FormatError::kBadChunkCrc;
    }

    ChunkView view;
    view.header = header;
    view.stored_payload = stored;

    if ((header.flags & kChfCompressed) == 0) {
        if (header.stored_size != header.payload_size) {
            return FormatError::kCompressedMismatch;
        }
        view.payload = stored;
    } else {
        if (!allow_compression) {
            return FormatError::kBadChunkType;
        }
        if (stored.size() < 6) {
            return FormatError::kCompressedMismatch;
        }
        const uint16_t codec_id = util::load_u16_le(stored.data());
        const uint32_t uncompressed_size = util::load_u32_le(stored.data() + 2);
        if (uncompressed_size != header.payload_size) {
            return FormatError::kCompressedMismatch;
        }
        if (codec_id == kCodecStore) {
            return FormatError::kCompressedMismatch;  // STORE is never flagged compressed
        }
        // DGLZ and every other codec are implemented by another module.
        return FormatError::kUnsupportedCodec;
    }

    const uint64_t padding = pad_to_8(header.stored_size);
    if (padding > archive.size() - payload_start - header.stored_size) {
        return FormatError::kTruncated;
    }
    const std::span<const std::byte> pad_bytes = archive.subspan(
        static_cast<std::size_t>(payload_start + header.stored_size), static_cast<std::size_t>(padding));
    if (std::any_of(pad_bytes.begin(), pad_bytes.end(), [](std::byte b) { return b != std::byte{0}; })) {
        return FormatError::kNonZeroPadding;
    }

    view.next_offset = payload_start + header.stored_size + padding;
    return view;
}

std::vector<std::byte> build_store_chunk(uint32_t type, uint16_t version, std::span<const std::byte> payload) {
    ChunkHeader header;
    header.type = type;
    header.version = version;
    header.flags = 0;
    header.payload_size = payload.size();
    header.stored_size = payload.size();
    header.crc32c = util::crc32c(payload);

    BufferWriter writer;
    writer.reserve(kChunkHeaderSize + payload.size() + 8);
    std::array<std::byte, kChunkHeaderSize> header_bytes{};
    (void)encode_chunk_header(header, header_bytes);  // cannot fail: all fields are in range
    writer.bytes(header_bytes);
    writer.bytes(payload);
    writer.zeros(static_cast<std::size_t>(pad_to_8(payload.size())));
    return writer.take();
}

}  // namespace digamma::format
