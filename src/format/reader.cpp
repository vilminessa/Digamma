#include "digamma/format/reader.hpp"

#include <algorithm>
#include <array>
#include <new>
#include <utility>

#include "digamma/format/chunk.hpp"

namespace digamma::format {
namespace {

// Every byte in [from, to) must exist and be zero.
FormatError require_zero_padding(ByteSource& source, uint64_t from, uint64_t to) noexcept {
    if (from > to || to > source.size()) {
        return FormatError::kBadChunkOrder;
    }
    std::array<std::byte, 4096> buffer{};
    uint64_t offset = from;
    while (offset < to) {
        const uint64_t count = std::min<uint64_t>(buffer.size(), to - offset);
        const std::span<std::byte> chunk(buffer.data(), static_cast<std::size_t>(count));
        if (const FormatError error = source.read(offset, chunk); error != FormatError::kOk) {
            return error;
        }
        for (std::size_t index = 0; index < chunk.size(); ++index) {
            if (chunk[index] != std::byte{0}) {
                return FormatError::kNonZeroPadding;
            }
        }
        offset += count;
    }
    return FormatError::kOk;
}

// Returns the logical payload of a chunk: the stored bytes for STORE, the
// decoded codec bitstream otherwise.
Result<std::vector<std::byte>> decode_payload(const ChunkData& chunk, const ChunkDecoder& decoder,
                                              std::span<const CodecInfo> codec_table) noexcept {
    if (!chunk.codec) {
        return std::vector<std::byte>(chunk.payload);
    }
    return decoder.decode(chunk.codec->codec_id, chunk.codec_bitstream(), chunk.codec->uncompressed_size,
                          codec_table);
}

// Verifies one BLKX record against the BLK header it points at. Payload
// checksums are not read here (verification level `l`); they are checked when a
// block is decoded.
FormatError validate_block(ByteSource& source, uint64_t index, const BlockIndexEntry& entry,
                           uint64_t content_start, uint64_t toc_offset, uint64_t block_alignment,
                           BlockInfo& out) noexcept {
    if (entry.offset % block_alignment != 0) {
        return FormatError::kBadAlignment;
    }
    if (entry.offset < content_start || entry.offset > source.size() ||
        kBlockHeaderSize + static_cast<uint64_t>(entry.compressed_size) > source.size() - entry.offset) {
        return FormatError::kOffsetOutOfRange;
    }
    if (entry.offset + kBlockHeaderSize + entry.compressed_size > toc_offset) {
        return FormatError::kOffsetOutOfRange;  // blocks live before the TOC
    }

    std::array<std::byte, kBlockHeaderSize> header_bytes{};
    if (const FormatError error = source.read(entry.offset, header_bytes); error != FormatError::kOk) {
        return error;
    }
    const Result<BlockHeader> decoded =
        decode_block_header(std::span<const std::byte, kBlockHeaderSize>(header_bytes));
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

    bool checksum_supported = true;
    if ((entry.flags & kBlkfChecksum) != 0) {
        if (block.payload_checksum != entry.checksum) {
            return FormatError::kBadBlockIndex;
        }
        if (entry.checksum_alg == 0) {
            return FormatError::kBadChecksumAlg;
        }
        // Only CRC32C is implemented; 2..4 are reserved in v1 (FORMAT.md §12).
        checksum_supported = entry.checksum_alg == 1;
    }

    out.index = entry;
    out.header = block;
    out.checksum_supported = checksum_supported;
    return FormatError::kOk;
}

}  // namespace

Result<std::vector<std::byte>> StoreOnlyDecoder::decode(uint16_t codec_id,
                                                        std::span<const std::byte> bitstream,
                                                        uint64_t uncompressed_size,
                                                        std::span<const CodecInfo> codec_table) const {
    (void)codec_id;
    (void)bitstream;
    (void)uncompressed_size;
    (void)codec_table;
    return FormatError::kUnsupportedCodec;
}

Result<ArchiveReader> ArchiveReader::open(std::unique_ptr<ByteSource> source,
                                          const ChunkDecoder& decoder) noexcept {
    try {
        return open_impl(std::move(source), decoder);
    } catch (const std::bad_alloc&) {
        // open() is noexcept: an allocation failure becomes a format error
        // instead of terminating the process.
        return FormatError::kOutOfMemory;
    }
}

Result<ArchiveReader> ArchiveReader::open_impl(std::unique_ptr<ByteSource> source,
                                               const ChunkDecoder& decoder) {
    if (!source) {
        return FormatError::kIoError;
    }

    ArchiveReader reader;
    reader.source_ = std::move(source);
    const uint64_t archive_size = reader.source_->size();
    if (archive_size < kFileHeaderSize) {
        return FormatError::kTruncated;
    }

    std::array<std::byte, kFileHeaderSize> header_bytes{};
    if (const FormatError error = reader.source_->read(0, header_bytes); error != FormatError::kOk) {
        return error;
    }
    const Result<FileHeader> header =
        decode_file_header(std::span<const std::byte, kFileHeaderSize>(header_bytes));
    if (!header.ok()) {
        return header.error();
    }
    reader.header_ = header.value();

    const Result<FooterLocation> footer_location = find_footer(*reader.source_);
    if (!footer_location.ok()) {
        return footer_location.error();
    }
    reader.footer_ = footer_location.value().footer;

    if (reader.footer_.flags != static_cast<uint32_t>(reader.header_.flags_required)) {
        return FormatError::kFlagMismatch;
    }
    // The footer is authoritative. A concrete header hint that disagrees is
    // corruption; UINT64_MAX in the header means "absent/unknown".
    const auto contradicts = [](uint64_t header_value, uint64_t footer_value) {
        return header_value != kNoOffset && header_value != footer_value;
    };
    if (contradicts(reader.header_.toc_offset, reader.footer_.toc_offset) ||
        contradicts(reader.header_.blkx_offset, reader.footer_.blkx_offset) ||
        contradicts(reader.header_.pathx_offset, reader.footer_.pathx_offset)) {
        return FormatError::kOffsetMismatch;
    }
    if (footer_location.value().offset + kFooterSize != archive_size) {
        return FormatError::kTrailingData;  // v1 forbids anything after the footer
    }
    if (reader.footer_.toc_offset < kFileHeaderSize) {
        return FormatError::kOffsetOutOfRange;
    }

    // TOC first: it carries the codec table that parameterises every later
    // payload. The TOC itself can only use the codec defaults.
    const Result<ChunkData> toc_chunk = read_chunk(*reader.source_, reader.footer_.toc_offset, true);
    if (!toc_chunk.ok()) {
        return toc_chunk.error();
    }
    if (toc_chunk.value().header.type != kChunkToc) {
        return FormatError::kBadChunkType;
    }
    if (toc_chunk.value().header.version != 1) {
        return FormatError::kBadChunkVersion;
    }
    if (toc_chunk.value().header.stored_size != reader.footer_.toc_size) {
        return FormatError::kBadChunkOrder;
    }
    {
        const Result<std::vector<std::byte>> payload =
            decode_payload(toc_chunk.value(), decoder, std::span<const CodecInfo>());
        if (!payload.ok()) {
            return payload.error();
        }
        const Result<Toc> toc = decode_toc(payload.value());
        if (!toc.ok()) {
            return toc.error();
        }
        reader.toc_ = std::move(toc.value());
    }
    const std::span<const CodecInfo> codec_table(reader.toc_.codecs);

    // Optional META chunk directly at header_size, decoded with the TOC table.
    uint64_t content_start = kFileHeaderSize;
    if (reader.header_.has_meta()) {
        const Result<ChunkData> meta_chunk = read_chunk(*reader.source_, kFileHeaderSize, true);
        if (!meta_chunk.ok()) {
            return meta_chunk.error();
        }
        if (meta_chunk.value().header.type != kChunkMeta) {
            return FormatError::kBadChunkType;
        }
        if (meta_chunk.value().header.version != 1) {
            return FormatError::kBadChunkVersion;
        }
        const Result<std::vector<std::byte>> payload = decode_payload(meta_chunk.value(), decoder, codec_table);
        if (!payload.ok()) {
            return payload.error();
        }
        const Result<MetaInfo> meta = decode_meta(payload.value());
        if (!meta.ok()) {
            return meta.error();
        }
        reader.meta_ = std::move(meta.value());
        reader.has_meta_ = true;
        content_start = meta_chunk.value().next_offset;
    }

    uint64_t cursor = toc_chunk.value().next_offset;

    // BLKX: mandatory when block_count > 0.
    const bool block_count_known = reader.header_.block_count != kNoOffset;
    uint64_t block_count = block_count_known ? reader.header_.block_count : 0;
    if (reader.footer_.blkx_offset != kNoOffset) {
        if (const FormatError padding = require_zero_padding(*reader.source_, cursor, reader.footer_.blkx_offset);
            padding != FormatError::kOk) {
            return padding;
        }
        const Result<ChunkData> blkx_chunk = read_chunk(*reader.source_, reader.footer_.blkx_offset, false);
        if (!blkx_chunk.ok()) {
            return blkx_chunk.error();
        }
        if (blkx_chunk.value().header.type != kChunkBlkx) {
            return FormatError::kBadChunkType;
        }
        if (blkx_chunk.value().header.version != 1) {
            return FormatError::kBadChunkVersion;
        }
        if (blkx_chunk.value().header.stored_size != reader.footer_.blkx_size) {
            return FormatError::kBadChunkOrder;
        }
        if (blkx_chunk.value().header.payload_size % kBlockIndexEntrySize != 0) {
            return FormatError::kBlockCountMismatch;
        }
        const uint64_t count = blkx_chunk.value().header.payload_size / kBlockIndexEntrySize;
        if (block_count_known && block_count != count) {
            return FormatError::kBlockCountMismatch;
        }
        block_count = count;
        if (block_count > kMaxBlockCount) {
            return FormatError::kTooManyBlocks;
        }
        const Result<std::vector<BlockIndexEntry>> index =
            decode_block_index(blkx_chunk.value().payload, block_count);
        if (!index.ok()) {
            return index.error();
        }

        reader.blocks_.reserve(index.value().size());
        uint64_t previous_end = 0;
        for (uint64_t block = 0; block < block_count; ++block) {
            BlockInfo info;
            const FormatError error =
                validate_block(*reader.source_, block, index.value()[static_cast<std::size_t>(block)],
                               content_start, reader.footer_.toc_offset, reader.header_.block_alignment, info);
            if (error != FormatError::kOk) {
                return error;
            }
            if (block > 0 && info.index.offset < previous_end) {
                return FormatError::kBlockOverlap;
            }
            previous_end = info.index.offset + kBlockHeaderSize + info.index.compressed_size;
            reader.blocks_.push_back(info);
        }
        cursor = blkx_chunk.value().next_offset;
    } else if (block_count_known && block_count != 0) {
        return FormatError::kBlockCountMismatch;  // BLKX is required
    }

    // The block region [content_start, toc_offset) is zero padding around the
    // blocks: header/meta tail, alignment gaps and the tail before the TOC.
    {
        uint64_t start = content_start;
        for (const BlockInfo& block : reader.blocks_) {
            if (const FormatError padding =
                    require_zero_padding(*reader.source_, start, block.index.offset);
                padding != FormatError::kOk) {
                return padding;
            }
            start = block.index.offset + kBlockHeaderSize + block.index.compressed_size;
        }
        if (const FormatError padding =
                require_zero_padding(*reader.source_, start, reader.footer_.toc_offset);
            padding != FormatError::kOk) {
            return padding;
        }
    }

    // PATHX (optional).
    if (reader.footer_.pathx_offset != kNoOffset) {
        if (const FormatError padding = require_zero_padding(*reader.source_, cursor, reader.footer_.pathx_offset);
            padding != FormatError::kOk) {
            return padding;
        }
        const Result<ChunkData> pathx_chunk = read_chunk(*reader.source_, reader.footer_.pathx_offset, true);
        if (!pathx_chunk.ok()) {
            return pathx_chunk.error();
        }
        if (pathx_chunk.value().header.type != kChunkPathx) {
            return FormatError::kBadChunkType;
        }
        if (pathx_chunk.value().header.version != 1) {
            return FormatError::kBadChunkVersion;
        }
        if (pathx_chunk.value().header.stored_size != reader.footer_.pathx_size) {
            return FormatError::kBadChunkOrder;
        }
        const Result<std::vector<std::byte>> payload = decode_payload(pathx_chunk.value(), decoder, codec_table);
        if (!payload.ok()) {
            return payload.error();
        }
        const Result<Pathx> pathx = decode_pathx(payload.value(), reader.toc_.entries.size());
        if (!pathx.ok()) {
            return pathx.error();
        }
        reader.pathx_ = std::move(pathx.value());
        reader.has_pathx_ = true;
        cursor = pathx_chunk.value().next_offset;
    }

    if (const FormatError padding =
            require_zero_padding(*reader.source_, cursor, footer_location.value().offset);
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

Result<ArchiveReader> ArchiveReader::open(std::span<const std::byte> archive,
                                          const ChunkDecoder& decoder) noexcept {
    try {
        return open(make_span_source(archive), decoder);
    } catch (const std::bad_alloc&) {
        return FormatError::kOutOfMemory;
    }
}

Result<ArchiveReader> ArchiveReader::open(std::span<const std::byte> archive) noexcept {
    const StoreOnlyDecoder decoder;
    return open(archive, decoder);
}

Result<ArchiveReader> ArchiveReader::open_file(const std::filesystem::path& path,
                                               const ChunkDecoder& decoder) noexcept {
    try {
        Result<std::unique_ptr<ByteSource>> source = open_file_source(path);
        if (!source.ok()) {
            return source.error();
        }
        return open(std::move(source.value()), decoder);
    } catch (const std::bad_alloc&) {
        return FormatError::kOutOfMemory;
    }
}

Result<ArchiveReader> ArchiveReader::open_file(const std::filesystem::path& path) noexcept {
    const StoreOnlyDecoder decoder;
    return open_file(path, decoder);
}

Result<std::vector<std::byte>> ArchiveReader::read_block_payload(uint64_t index) const noexcept {
    try {
        if (index >= blocks_.size()) {
            return FormatError::kBadBlockIndex;
        }
        const BlockIndexEntry& entry = blocks_[static_cast<std::size_t>(index)].index;
        return source_->read_bytes(entry.offset + kBlockHeaderSize, entry.compressed_size);
    } catch (const std::bad_alloc&) {
        return FormatError::kOutOfMemory;
    }
}

}  // namespace digamma::format
