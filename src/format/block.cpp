#include "digamma/format/block.hpp"

#include <algorithm>

#include "digamma/util/byte_io.hpp"
#include "digamma/util/crc32c.hpp"

namespace digamma::format {
namespace {

constexpr std::size_t kBlockHeaderCrcCoverage = 0x14;  // bytes 0x00..0x13

}  // namespace

FormatError encode_block_header(const BlockHeader& block, std::span<std::byte, kBlockHeaderSize> out) noexcept {
    if ((block.flags & ~kBlkfKnownMask) != 0) {
        return FormatError::kBadBlockFlags;
    }
    for (std::size_t index = 0; index < out.size(); ++index) {
        out[index] = std::byte{0};
    }
    for (std::size_t index = 0; index < kBlockMagic.size(); ++index) {
        out[index] = kBlockMagic[index];
    }
    util::store_u32_le(out.data() + 0x04, block.block_index);
    util::store_u32_le(out.data() + 0x08, block.compressed_size);
    util::store_u32_le(out.data() + 0x0C, block.uncompressed_size);
    util::store_u16_le(out.data() + 0x10, block.codec_id);
    util::store_u16_le(out.data() + 0x12, block.flags);
    const uint32_t crc = util::crc32c(out.first(kBlockHeaderCrcCoverage));
    util::store_u32_le(out.data() + 0x14, crc);
    util::store_u64_le(out.data() + 0x18, block.payload_checksum);
    return FormatError::kOk;
}

Result<BlockHeader> decode_block_header(std::span<const std::byte, kBlockHeaderSize> in) noexcept {
    if (!std::equal(kBlockMagic.begin(), kBlockMagic.end(), in.begin())) {
        return FormatError::kUnknownCriticalChunk;
    }

    BlockHeader block;
    block.block_index = util::load_u32_le(in.data() + 0x04);
    block.compressed_size = util::load_u32_le(in.data() + 0x08);
    block.uncompressed_size = util::load_u32_le(in.data() + 0x0C);
    block.codec_id = util::load_u16_le(in.data() + 0x10);
    block.flags = util::load_u16_le(in.data() + 0x12);
    block.hdr_crc32c = util::load_u32_le(in.data() + 0x14);
    block.payload_checksum = util::load_u64_le(in.data() + 0x18);

    if (util::crc32c(in.first(kBlockHeaderCrcCoverage)) != block.hdr_crc32c) {
        return FormatError::kBadBlockCrc;
    }
    if ((block.flags & ~kBlkfKnownMask) != 0) {
        return FormatError::kBadBlockFlags;
    }
    if (block.uncompressed_size == 0 || block.uncompressed_size > kMaxBlockUncompressed) {
        return FormatError::kBlockSizeOutOfRange;
    }

    const bool compressed = (block.flags & kBlkfCompressed) != 0;
    if (block.codec_id == kCodecStore) {
        if (compressed || block.compressed_size != block.uncompressed_size) {
            return FormatError::kBadBlockFlags;
        }
    } else if (!compressed) {
        return FormatError::kBadBlockFlags;
    }

    return block;
}

FormatError encode_block_index_entry(const BlockIndexEntry& entry,
                                     std::span<std::byte, kBlockIndexEntrySize> out) noexcept {
    if ((entry.flags & ~kBlkfKnownMask) != 0) {
        return FormatError::kBadBlockFlags;
    }
    util::store_u64_le(out.data() + 0x00, entry.offset);
    util::store_u32_le(out.data() + 0x08, entry.compressed_size);
    util::store_u32_le(out.data() + 0x0C, entry.uncompressed_size);
    util::store_u16_le(out.data() + 0x10, entry.codec_id);
    util::store_u16_le(out.data() + 0x12, entry.flags);
    util::store_u32_le(out.data() + 0x14, entry.checksum_alg);
    util::store_u64_le(out.data() + 0x18, entry.checksum);
    return FormatError::kOk;
}

Result<BlockIndexEntry> decode_block_index_entry(std::span<const std::byte, kBlockIndexEntrySize> in) noexcept {
    BlockIndexEntry entry;
    entry.offset = util::load_u64_le(in.data() + 0x00);
    entry.compressed_size = util::load_u32_le(in.data() + 0x08);
    entry.uncompressed_size = util::load_u32_le(in.data() + 0x0C);
    entry.codec_id = util::load_u16_le(in.data() + 0x10);
    entry.flags = util::load_u16_le(in.data() + 0x12);
    entry.checksum_alg = util::load_u32_le(in.data() + 0x14);
    entry.checksum = util::load_u64_le(in.data() + 0x18);

    if ((entry.flags & ~kBlkfKnownMask) != 0) {
        return FormatError::kBadBlockFlags;
    }
    return entry;
}

std::vector<std::byte> encode_block_index(std::span<const BlockIndexEntry> entries) {
    std::vector<std::byte> out(entries.size() * kBlockIndexEntrySize);
    for (std::size_t index = 0; index < entries.size(); ++index) {
        const std::span<std::byte, kBlockIndexEntrySize> record(
            out.data() + index * kBlockIndexEntrySize, kBlockIndexEntrySize);
        // Flags were validated when the entry was created; ignore the result here.
        (void)encode_block_index_entry(entries[index], record);
    }
    return out;
}

Result<std::vector<BlockIndexEntry>> decode_block_index(std::span<const std::byte> payload,
                                                        uint64_t expected_count) noexcept {
    if (expected_count > kMaxBlockCount) {
        return FormatError::kTooManyBlocks;
    }
    if (payload.size() != expected_count * kBlockIndexEntrySize) {
        return FormatError::kBlockCountMismatch;
    }

    std::vector<BlockIndexEntry> entries;
    entries.reserve(static_cast<std::size_t>(expected_count));
    for (uint64_t index = 0; index < expected_count; ++index) {
        const auto record = std::span<const std::byte, kBlockIndexEntrySize>(
            payload.data() + index * kBlockIndexEntrySize, kBlockIndexEntrySize);
        const Result<BlockIndexEntry> decoded = decode_block_index_entry(record);
        if (!decoded.ok()) {
            return decoded.error();
        }
        entries.push_back(decoded.value());
    }
    return entries;
}

}  // namespace digamma::format
