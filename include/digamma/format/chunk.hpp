#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "digamma/format/constants.hpp"
#include "digamma/format/errors.hpp"

namespace digamma::format {

class ByteSource;

// 32-byte chunk header, followed on disk by stored_size payload bytes and zero
// padding up to a multiple of 8.
struct ChunkHeader {
    uint32_t type = 0;      // FourCC
    uint16_t version = 0;
    uint16_t flags = 0;
    uint64_t payload_size = 0;  // logical size
    uint64_t stored_size = 0;   // physical size
    uint32_t crc32c = 0;        // over the stored payload
};

// Codec frame at the start of a compressed chunk payload.
struct CodecFrame {
    uint16_t codec_id = 0;
    uint32_t uncompressed_size = 0;
};

// One chunk read from an archive. The format layer validates the framing only:
// it does not decompress the codec bitstream. Callers decode it through their
// own codec registry.
struct ChunkData {
    ChunkHeader header;
    // Stored bytes as they appear on disk (the codec frame is included when
    // the chunk is compressed).
    std::vector<std::byte> payload;
    std::optional<CodecFrame> codec;  // set iff CHF_COMPRESSED
    uint64_t next_offset = 0;

    // The stored payload for an uncompressed chunk, otherwise the bytes after
    // the 6-byte codec frame.
    [[nodiscard]] std::span<const std::byte> codec_bitstream() const noexcept {
        const std::span<const std::byte> stored(payload);
        return codec ? stored.subspan(6) : stored;
    }
};

// Historical name kept for existing call sites.
using ChunkView = ChunkData;

[[nodiscard]] FormatError encode_chunk_header(const ChunkHeader& header,
                                              std::span<std::byte, kChunkHeaderSize> out) noexcept;

[[nodiscard]] Result<ChunkHeader> decode_chunk_header(std::span<const std::byte, kChunkHeaderSize> in) noexcept;

// Reads a chunk at offset. allow_compression must be false for BLKX. Validates
// class/type, critical flags, bounds, CRC, sizes and zero padding. A compressed
// chunk is returned with its codec frame; it is never decoded here.
[[nodiscard]] Result<ChunkData> read_chunk(ByteSource& source, uint64_t offset, bool allow_compression) noexcept;

// Convenience overload over an in-memory archive.
[[nodiscard]] Result<ChunkData> read_chunk(std::span<const std::byte> archive, uint64_t offset,
                                          bool allow_compression) noexcept;

// Builds a complete STORE chunk (header + payload + padding) ready to append.
[[nodiscard]] std::vector<std::byte> build_store_chunk(uint32_t type, uint16_t version,
                                                       std::span<const std::byte> payload);

}  // namespace digamma::format
