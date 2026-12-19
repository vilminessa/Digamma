#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "digamma/format/constants.hpp"
#include "digamma/format/errors.hpp"

namespace digamma::format {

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

// A chunk read from an archive plus the offset where the next structure starts.
struct ChunkView {
    ChunkHeader header;
    std::span<const std::byte> stored_payload;
    std::span<const std::byte> payload;  // decoded payload (== stored for STORE)
    uint64_t next_offset = 0;
};

[[nodiscard]] FormatError encode_chunk_header(const ChunkHeader& header,
                                              std::span<std::byte, kChunkHeaderSize> out) noexcept;

[[nodiscard]] Result<ChunkHeader> decode_chunk_header(std::span<const std::byte, kChunkHeaderSize> in) noexcept;

// Reads a chunk at offset. allow_compression must be false for BLKX. In this
// task only STORE is implemented, so a compressed chunk reports
// kUnsupportedCodec. Validates CRC, sizes, critical flags and zero padding.
[[nodiscard]] Result<ChunkView> read_chunk(std::span<const std::byte> archive, uint64_t offset,
                                          bool allow_compression) noexcept;

// Builds a complete STORE chunk (header + payload + padding) ready to append.
[[nodiscard]] std::vector<std::byte> build_store_chunk(uint32_t type, uint16_t version,
                                                       std::span<const std::byte> payload);

}  // namespace digamma::format
