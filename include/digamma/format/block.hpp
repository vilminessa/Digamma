#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "digamma/format/constants.hpp"
#include "digamma/format/errors.hpp"

namespace digamma::format {

// 32-byte header that starts every block. Payload follows immediately.
struct BlockHeader {
    uint32_t block_index = 0;
    uint32_t compressed_size = 0;
    uint32_t uncompressed_size = 0;
    uint16_t codec_id = 0;
    uint16_t flags = 0;
    uint32_t hdr_crc32c = 0;  // recomputed by encode_block_header
    uint64_t payload_checksum = 0;
};

// 32-byte BLKX record describing one block.
struct BlockIndexEntry {
    uint64_t offset = 0;  // points at the BLK header; payload at offset + 32
    uint32_t compressed_size = 0;
    uint32_t uncompressed_size = 0;
    uint16_t codec_id = 0;
    uint16_t flags = 0;
    uint32_t checksum_alg = 0;
    uint64_t checksum = 0;
};

[[nodiscard]] FormatError encode_block_header(const BlockHeader& block,
                                             std::span<std::byte, kBlockHeaderSize> out) noexcept;
[[nodiscard]] Result<BlockHeader> decode_block_header(std::span<const std::byte, kBlockHeaderSize> in) noexcept;

[[nodiscard]] FormatError encode_block_index_entry(const BlockIndexEntry& entry,
                                                  std::span<std::byte, kBlockIndexEntrySize> out) noexcept;
[[nodiscard]] Result<BlockIndexEntry> decode_block_index_entry(
    std::span<const std::byte, kBlockIndexEntrySize> in) noexcept;

// BLKX payload: block_count records, in block_index order.
[[nodiscard]] std::vector<std::byte> encode_block_index(std::span<const BlockIndexEntry> entries);
[[nodiscard]] Result<std::vector<BlockIndexEntry>> decode_block_index(std::span<const std::byte> payload,
                                                                     uint64_t expected_count) noexcept;

}  // namespace digamma::format
