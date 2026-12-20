#include "digamma/format/reader.hpp"

#include <array>
#include <fstream>
#include <utility>

#include "digamma/format/chunk.hpp"
#include "digamma/util/crc32c.hpp"

namespace digamma::format {
namespace {

// Every byte in [from, to) must exist and be zero.
FormatError require_zero_padding(std::span<const std::byte> archive, uint64_t from, uint64_t to) noexcept {
    if (from > to || to > archive.size()) {
        return FormatError::kBadChunkOrder;
    }
    for (uint64_t offset = from; offset < to; ++offset) {
        if (archive[static_cast<std::size_t>(offset)] != std::byte{0}) {
            return FormatError::kNonZeroPadding;
        }
    }
    return FormatError::kOk;
}

// Verifies one BLKX record against the BLK header it points at and the payload
// checksum (when the algorithm is implemented).
FormatError validate_block(std::span<const std::byte> archive, uint64_t index, const BlockIndexEntry& entry,
                           uint64_t content_start, uint64_t toc_offset, uint64_t block_alignment,
                           BlockInfo& out) noexcept {
    if (entry.offset % block_alignment != 0) {
        return FormatError::kBadAlignment;
    }
    if (entry.offset < content_start || entry.offset > archive.size() ||
        kBlockHeaderSize + static_cast<uint64_t>(entry.compressed_size) > archive.size() - entry.offset) {
        return FormatError::kOffsetOutOfRange;
    }
    if (entry.offset + kBlockHeaderSize + entry.compressed_size > toc_offset) {
        return FormatError::kOffsetOutOfRange;  // blocks live before the TOC
    }

    const auto header_span = std::span<const std::byte, kBlockHeaderSize>(
        archive.data() + entry.offset, kBlockHeaderSize);
    const Result<BlockHeader> decoded = decode_block_header(header_span);
    if (!decoded.ok()) {
        return decoded.error();
    }
    const BlockHeader block = decoded.value();

    if (block.block_index != index) {
        return FormatError::kBadBlockIndex;
    }
    if (block.compressed_size != entry.compressed_size || block.uncompressed_size != entry.uncompressed_size ||
        block.codec_id != entry.codec_id || block.flags != entry.flags) {
        return FormatError::kBadBlockIndex;
    }
    if (block.codec_id != kCodecStore) {
        return FormatError::kUnsupportedCodec;  // "codec not supported yet"
    }
    bool checksum_supported = true;
    if ((entry.flags & kBlkfChecksum) != 0) {
        if (block.payload_checksum != entry.checksum) {
            return FormatError::kBadBlockIndex;
        }
        switch (entry.checksum_alg) {
            case 0:
                return FormatError::kBadChecksumAlg;
            case 1: {  // CRC32C of the uncompressed payload, zero-extended to u64
                const std::span<const std::byte> payload(archive.data() + entry.offset + kBlockHeaderSize,
                                                        entry.compressed_size);
                const uint32_t crc = util::crc32c(payload);
                if (entry.checksum != static_cast<uint64_t>(crc)) {
                    return FormatError::kBadBlockCrc;
                }
                break;
            }
            default:
                // XXH3 / BLAKE3 (alg 2..4) and unknown algorithms are reserved
                // in v1: skip verification but let the caller warn.
                checksum_supported = false;
                break;
        }
    }

    out.index = entry;
    out.header = block;
    out.checksum_supported = checksum_supported;
    return FormatError::kOk;
}

}  // namespace

Result<ArchiveReader> ArchiveReader::open(std::span<const std::byte> archive) noexcept {
    if (archive.size() < kFileHeaderSize) {
        return FormatError::kTruncated;
    }

    const auto header_span =
        std::span<const std::byte, kFileHeaderSize>(archive.data(), kFileHeaderSize);
    const Result<FileHeader> header = decode_file_header(header_span);
    if (!header.ok()) {
        return header.error();
    }

    ArchiveReader reader;
    reader.header_ = header.value();

    const Result<FooterLocation> footer_location = find_footer(archive);
    if (!footer_location.ok()) {
        return footer_location.error();
    }
    reader.footer_ = footer_location.value().footer;

    if (reader.footer_.flags != static_cast<uint32_t>(reader.header_.flags_required)) {
        return FormatError::kFlagMismatch;
    }
    // The footer is authoritative. A concrete header hint that disagrees is
    // corruption; UINT64_MAX in the header means "absent/unknown" and is not a
    // contradiction.
    const auto contradicts = [](uint64_t header_value, uint64_t footer_value) {
        return header_value != kNoOffset && header_value != footer_value;
    };
    if (contradicts(reader.header_.toc_offset, reader.footer_.toc_offset) ||
        contradicts(reader.header_.blkx_offset, reader.footer_.blkx_offset) ||
        contradicts(reader.header_.pathx_offset, reader.footer_.pathx_offset)) {
        return FormatError::kOffsetMismatch;
    }
    if (footer_location.value().offset + kFooterSize != archive.size()) {
        return FormatError::kTrailingData;  // v1 forbids anything after the footer
    }
    if (reader.footer_.toc_offset < kFileHeaderSize) {
        return FormatError::kOffsetOutOfRange;
    }

    // Optional META chunk directly at header_size.
    uint64_t content_start = kFileHeaderSize;
    if (reader.header_.has_meta()) {
        const Result<ChunkView> meta_view = read_chunk(archive, kFileHeaderSize, true);
        if (!meta_view.ok()) {
            return meta_view.error();
        }
        if (meta_view.value().header.type != kChunkMeta) {
            return FormatError::kBadChunkType;
        }
        if (meta_view.value().header.version != 1) {
            return FormatError::kBadChunkVersion;
        }
        const Result<MetaInfo> meta = decode_meta(meta_view.value().payload);
        if (!meta.ok()) {
            return meta.error();
        }
        reader.meta_ = std::move(meta.value());
        reader.has_meta_ = true;
        content_start = meta_view.value().next_offset;
    }

    // TOC (mandatory).
    const Result<ChunkView> toc_view = read_chunk(archive, reader.footer_.toc_offset, true);
    if (!toc_view.ok()) {
        return toc_view.error();
    }
    if (toc_view.value().header.type != kChunkToc) {
        return FormatError::kBadChunkType;
    }
    if (toc_view.value().header.version != 1) {
        return FormatError::kBadChunkVersion;
    }
    if (toc_view.value().header.stored_size != reader.footer_.toc_size) {
        return FormatError::kBadChunkOrder;
    }
    const Result<Toc> toc = decode_toc(toc_view.value().payload);
    if (!toc.ok()) {
        return toc.error();
    }
    reader.toc_ = std::move(toc.value());

    uint64_t cursor = toc_view.value().next_offset;

    // BLKX: mandatory when block_count > 0.
    bool block_count_known = reader.header_.block_count != kNoOffset;
    uint64_t block_count = block_count_known ? reader.header_.block_count : 0;
    if (reader.footer_.blkx_offset != kNoOffset) {
        if (const FormatError padding = require_zero_padding(archive, cursor, reader.footer_.blkx_offset);
            padding != FormatError::kOk) {
            return padding;
        }
        const Result<ChunkView> blkx_view = read_chunk(archive, reader.footer_.blkx_offset, false);
        if (!blkx_view.ok()) {
            return blkx_view.error();
        }
        if (blkx_view.value().header.type != kChunkBlkx) {
            return FormatError::kBadChunkType;
        }
        if (blkx_view.value().header.version != 1) {
            return FormatError::kBadChunkVersion;
        }
        if (blkx_view.value().header.stored_size != reader.footer_.blkx_size) {
            return FormatError::kBadChunkOrder;
        }
        if (blkx_view.value().header.payload_size % kBlockIndexEntrySize != 0) {
            return FormatError::kBlockCountMismatch;
        }
        const uint64_t count = blkx_view.value().header.payload_size / kBlockIndexEntrySize;
        if (block_count_known && block_count != count) {
            return FormatError::kBlockCountMismatch;
        }
        block_count = count;
        if (block_count > kMaxBlockCount) {
            return FormatError::kTooManyBlocks;
        }
        const Result<std::vector<BlockIndexEntry>> index =
            decode_block_index(blkx_view.value().payload, block_count);
        if (!index.ok()) {
            return index.error();
        }

        reader.blocks_.reserve(index.value().size());
        uint64_t previous_end = 0;
        for (uint64_t block = 0; block < block_count; ++block) {
            BlockInfo info;
            const FormatError error = validate_block(archive, block, index.value()[static_cast<std::size_t>(block)],
                                                     content_start, reader.footer_.toc_offset,
                                                     reader.header_.block_alignment, info);
            if (error != FormatError::kOk) {
                return error;
            }
            if (block > 0 && info.index.offset < previous_end) {
                return FormatError::kBlockOverlap;
            }
            previous_end = info.index.offset + kBlockHeaderSize + info.index.compressed_size;
            reader.blocks_.push_back(info);
        }
        cursor = blkx_view.value().next_offset;
    } else if (block_count_known && block_count != 0) {
        return FormatError::kBlockCountMismatch;  // BLKX is required
    }

    // The block region [content_start, toc_offset) is zero padding around the
    // blocks: header/meta tail, alignment gaps and the tail before the TOC.
    {
        uint64_t start = content_start;
        for (const BlockInfo& block : reader.blocks_) {
            if (const FormatError padding = require_zero_padding(archive, start, block.index.offset);
                padding != FormatError::kOk) {
                return padding;
            }
            start = block.index.offset + kBlockHeaderSize + block.index.compressed_size;
        }
        if (const FormatError padding = require_zero_padding(archive, start, reader.footer_.toc_offset);
            padding != FormatError::kOk) {
            return padding;
        }
    }

    // PATHX (optional).
    if (reader.footer_.pathx_offset != kNoOffset) {
        if (const FormatError padding = require_zero_padding(archive, cursor, reader.footer_.pathx_offset);
            padding != FormatError::kOk) {
            return padding;
        }
        const Result<ChunkView> pathx_view = read_chunk(archive, reader.footer_.pathx_offset, true);
        if (!pathx_view.ok()) {
            return pathx_view.error();
        }
        if (pathx_view.value().header.type != kChunkPathx) {
            return FormatError::kBadChunkType;
        }
        if (pathx_view.value().header.version != 1) {
            return FormatError::kBadChunkVersion;
        }
        if (pathx_view.value().header.stored_size != reader.footer_.pathx_size) {
            return FormatError::kBadChunkOrder;
        }
        const Result<Pathx> pathx = decode_pathx(pathx_view.value().payload, reader.toc_.entries.size());
        if (!pathx.ok()) {
            return pathx.error();
        }
        reader.pathx_ = std::move(pathx.value());
        reader.has_pathx_ = true;
        cursor = pathx_view.value().next_offset;
    }

    if (const FormatError padding = require_zero_padding(archive, cursor, footer_location.value().offset);
        padding != FormatError::kOk) {
        return padding;
    }

    // EXTENTS must stay inside the blocks that BLKX describes.
    std::vector<uint64_t> block_sizes;
    block_sizes.reserve(reader.blocks_.size());
    for (const BlockInfo& block : reader.blocks_) {
        block_sizes.push_back(block.index.uncompressed_size);
    }
    if (const FormatError extents_error = validate_toc_against_blocks(reader.toc_, block_sizes);
        extents_error != FormatError::kOk) {
        return extents_error;
    }

    return std::move(reader);
}

Result<ArchiveReader> ArchiveReader::open_file(const std::filesystem::path& path) noexcept {
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    if (!stream) {
        return FormatError::kIoError;
    }
    const std::streamoff size = stream.tellg();
    if (size < 0) {
        return FormatError::kIoError;
    }
    std::vector<std::byte> data(static_cast<std::size_t>(size));
    stream.seekg(0, std::ios::beg);
    if (!data.empty() &&
        !stream.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()))) {
        return FormatError::kIoError;
    }
    return open(std::span<const std::byte>(data.data(), data.size()));
}

}  // namespace digamma::format
