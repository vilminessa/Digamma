#include "digamma/format/chunk.hpp"

#include <array>

#include "digamma/format/byte_source.hpp"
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

Result<ChunkData> read_chunk(ByteSource& source, uint64_t offset, bool allow_compression) noexcept {
    const uint64_t source_size = source.size();
    if (offset > source_size || source_size - offset < kChunkHeaderSize) {
        return FormatError::kTruncated;
    }

    std::array<std::byte, kChunkHeaderSize> header_bytes{};
    if (const FormatError error = source.read(offset, header_bytes); error != FormatError::kOk) {
        return error;
    }
    const Result<ChunkHeader> decoded =
        decode_chunk_header(std::span<const std::byte, kChunkHeaderSize>(header_bytes));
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
    if (header.stored_size > source_size - payload_start) {
        return FormatError::kTruncated;
    }

    ChunkData result;
    result.header = header;
    result.payload.resize(static_cast<std::size_t>(header.stored_size));
    if (const FormatError error = source.read(payload_start, result.payload);
        error != FormatError::kOk) {
        return error;
    }
    if (util::crc32c(result.payload) != header.crc32c) {
        return FormatError::kBadChunkCrc;
    }

    if ((header.flags & kChfCompressed) == 0) {
        if (header.stored_size != header.payload_size) {
            return FormatError::kCompressedMismatch;
        }
    } else {
        if (!allow_compression) {
            return FormatError::kBadChunkType;
        }
        if (result.payload.size() < 6) {
            return FormatError::kCompressedMismatch;
        }
        CodecFrame frame;
        frame.codec_id = util::load_u16_le(result.payload.data());
        frame.uncompressed_size = util::load_u32_le(result.payload.data() + 2);
        if (frame.uncompressed_size != header.payload_size) {
            return FormatError::kCompressedMismatch;
        }
        if (frame.codec_id == kCodecStore) {
            return FormatError::kCompressedMismatch;  // STORE is never flagged compressed
        }
        result.codec = frame;
    }

    const uint64_t padding = pad_to_8(header.stored_size);
    if (padding > source_size - payload_start - header.stored_size) {
        return FormatError::kTruncated;
    }
    if (padding > 0) {
        std::array<std::byte, 8> pad{};
        const std::span<std::byte> pad_span(pad.data(), static_cast<std::size_t>(padding));
        if (const FormatError error = source.read(payload_start + header.stored_size, pad_span);
            error != FormatError::kOk) {
            return error;
        }
        for (std::size_t index = 0; index < padding; ++index) {
            if (pad[index] != std::byte{0}) {
                return FormatError::kNonZeroPadding;
            }
        }
    }

    result.next_offset = payload_start + header.stored_size + padding;
    return result;
}

Result<ChunkData> read_chunk(std::span<const std::byte> archive, uint64_t offset,
                             bool allow_compression) noexcept {
    SpanByteSource source(archive);
    return read_chunk(source, offset, allow_compression);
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
