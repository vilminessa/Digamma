#include "digamma/core/reader.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "digamma/codec/dglz/dglz.hpp"
#include "digamma/format/block.hpp"
#include "digamma/format/chunk.hpp"
#include "digamma/format/constants.hpp"
#include "digamma/format/file_header.hpp"
#include "digamma/format/footer.hpp"
#include "digamma/format/toc.hpp"
#include "digamma/util/byte_io.hpp"
#include "digamma/util/crc32c.hpp"
#include "archive_internal.hpp"
#include "error_map.hpp"
#include "path_util.hpp"

namespace digamma::core {
namespace {

using detail::codec_status;
using detail::format_status;
using detail::OpenedArchive;

bool read_at(std::ifstream& stream, std::uint64_t offset, std::span<std::byte> out) {
    stream.clear();
    stream.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!stream) {
        return false;
    }
    if (out.empty()) {
        return true;
    }
    stream.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()));
    return stream.gcount() == static_cast<std::streamsize>(out.size());
}

struct FooterLocation {
    std::uint64_t offset = 0;
    format::Footer footer;
};

// Looks for a valid footer from the end of the file, in 64 KiB windows with
// kFooterSize-1 bytes of overlap (FORMAT.md §5.2).
Result<FooterLocation> read_footer(std::ifstream& stream, std::uint64_t file_size) {
    if (file_size < format::kFooterSize) {
        return {CoreError::kFormatError, "file is too small to hold a footer"};
    }

    // Fast path: in v1 the footer is the last 64 bytes.
    {
        std::array<std::byte, format::kFooterSize> bytes{};
        if (!read_at(stream, file_size - format::kFooterSize, bytes)) {
            return {CoreError::kIoError, "read footer"};
        }
        const format::Result<format::Footer> decoded = format::decode_footer(bytes);
        if (decoded.ok() && decoded.value().archive_size == file_size &&
            format::footer_bounds_valid(decoded.value())) {
            return FooterLocation{file_size - format::kFooterSize, decoded.value()};
        }
    }

    constexpr std::uint64_t kWindow = 64 * 1024;
    constexpr std::uint64_t kOverlap = format::kFooterSize - 1;
    std::uint64_t end = file_size;
    while (end > 0) {
        const std::uint64_t start = end > kWindow ? end - kWindow : 0;
        const std::uint64_t length = end - start;
        std::vector<std::byte> window(static_cast<std::size_t>(length));
        if (!read_at(stream, start, window)) {
            return {CoreError::kIoError, "read footer window"};
        }
        if (length >= format::kFooterSize) {
            for (std::uint64_t position = length - format::kFooterSize + 1; position-- > 0;) {
                if (!std::equal(format::kMagic2.begin(), format::kMagic2.end(),
                                window.begin() + static_cast<std::ptrdiff_t>(position))) {
                    continue;
                }
                const std::span<const std::byte, format::kFooterSize> candidate(
                    window.data() + position, format::kFooterSize);
                const format::Result<format::Footer> decoded = format::decode_footer(candidate);
                if (decoded.ok() && decoded.value().archive_size == file_size &&
                    format::footer_bounds_valid(decoded.value())) {
                    return FooterLocation{start + position, decoded.value()};
                }
            }
        }
        if (start == 0) {
            break;
        }
        end = start + kOverlap;
    }
    return {CoreError::kFormatError, "no valid footer found"};
}

struct ChunkData {
    format::ChunkHeader header;
    std::vector<std::byte> payload;
    std::uint64_t next_offset = 0;
};

// Reads one chunk at `offset`, validating the header, the stored payload CRC,
// the padding and (when compressed) the codec frame. `config` carries the
// codec parameters from the TOC codec table (DGLZ v1 defaults when unknown,
// e.g. for the TOC chunk itself, whose table is inside it).
Result<ChunkData> read_chunk_at(std::ifstream& stream, std::uint64_t file_size, std::uint64_t offset,
                                bool allow_compression,
                                const codec::dglz::Config& config = codec::dglz::Config{}) {
    if (offset > file_size || file_size - offset < format::kChunkHeaderSize) {
        return {CoreError::kFormatError, "chunk header out of range"};
    }

    std::array<std::byte, format::kChunkHeaderSize> header_bytes{};
    if (!read_at(stream, offset, header_bytes)) {
        return {CoreError::kIoError, "read chunk header"};
    }
    const format::Result<format::ChunkHeader> decoded = format::decode_chunk_header(header_bytes);
    if (!decoded.ok()) {
        return format_status(decoded.error(), "chunk header");
    }
    const format::ChunkHeader header = decoded.value();
    if (format::is_critical_chunk(header.type) && (header.flags & ~format::kChfKnownMask) != 0) {
        return {CoreError::kFormatError, "unknown chunk flags"};
    }

    const std::uint64_t payload_start = offset + format::kChunkHeaderSize;
    if (header.stored_size > file_size - payload_start) {
        return {CoreError::kFormatError, "chunk payload runs past the end of the file"};
    }
    std::vector<std::byte> stored(static_cast<std::size_t>(header.stored_size));
    if (!read_at(stream, payload_start, stored)) {
        return {CoreError::kIoError, "read chunk payload"};
    }
    if (util::crc32c(stored) != header.crc32c) {
        return {CoreError::kFormatError, "chunk payload CRC mismatch"};
    }

    const std::uint64_t padding = format::pad_to_8(header.stored_size);
    if (padding > file_size - payload_start - header.stored_size) {
        return {CoreError::kFormatError, "chunk padding runs past the end of the file"};
    }
    if (padding > 0) {
        std::array<std::byte, 8> pad{};
        if (!read_at(stream, payload_start + header.stored_size, std::span(pad).first(padding))) {
            return {CoreError::kIoError, "read chunk padding"};
        }
        for (std::size_t index = 0; index < padding; ++index) {
            if (pad[index] != std::byte{0}) {
                return {CoreError::kFormatError, "non-zero chunk padding"};
            }
        }
    }

    ChunkData result;
    result.header = header;
    result.next_offset = payload_start + header.stored_size + padding;

    if ((header.flags & format::kChfCompressed) == 0) {
        if (header.stored_size != header.payload_size) {
            return {CoreError::kFormatError, "stored_size != payload_size on an uncompressed chunk"};
        }
        result.payload = std::move(stored);
        return result;
    }

    if (!allow_compression) {
        return {CoreError::kFormatError, "compressed chunk not allowed here"};
    }
    if (stored.size() < 6) {
        return {CoreError::kFormatError, "truncated codec frame"};
    }
    const std::uint16_t codec_id = util::load_u16_le(stored.data());
    const std::uint32_t uncompressed_size = util::load_u32_le(stored.data() + 2);
    if (uncompressed_size != header.payload_size) {
        return {CoreError::kFormatError, "codec frame size does not match payload_size"};
    }
    if (codec_id == format::kCodecStore) {
        return {CoreError::kFormatError, "STORE is never flagged compressed"};
    }
    if (codec_id > 0xFF) {
        return {CoreError::kCodecError, "unknown chunk codec"};
    }
    const codec::dglz::Result decompressed = codec::dglz::decompress_with(
        static_cast<std::uint8_t>(codec_id), std::span<const std::byte>(stored).subspan(6), uncompressed_size,
        config);
    if (!decompressed.ok()) {
        return codec_status(decompressed.status, "decompress chunk");
    }
    result.payload = std::move(decompressed.bytes);
    return result;
}

Result<void> validate_blocks(OpenedArchive& archive, std::uint64_t content_start) {
    archive.checksum_supported.assign(archive.blocks.size(), true);
    std::uint64_t previous_end = content_start;
    for (std::uint64_t index = 0; index < archive.blocks.size(); ++index) {
        const format::BlockIndexEntry& entry = archive.blocks[static_cast<std::size_t>(index)];
        if (entry.offset % archive.header.block_alignment != 0) {
            return {CoreError::kFormatError, "block " + std::to_string(index) + " is not aligned"};
        }
        if (entry.offset < content_start || entry.offset > archive.footer.toc_offset ||
            format::kBlockHeaderSize + static_cast<std::uint64_t>(entry.compressed_size) >
                archive.footer.toc_offset - entry.offset) {
            return {CoreError::kFormatError, "block " + std::to_string(index) + " is out of range"};
        }
        if (entry.offset < previous_end) {
            return {CoreError::kFormatError, "block " + std::to_string(index) + " overlaps the previous block"};
        }

        std::array<std::byte, format::kBlockHeaderSize> header_bytes{};
        if (!read_at(archive.stream, entry.offset, header_bytes)) {
            return {CoreError::kIoError, "read block header " + std::to_string(index)};
        }
        const format::Result<format::BlockHeader> decoded = format::decode_block_header(header_bytes);
        if (!decoded.ok()) {
            return format_status(decoded.error(), "block header " + std::to_string(index));
        }
        const format::BlockHeader& header = decoded.value();
        if (header.block_index != index || header.compressed_size != entry.compressed_size ||
            header.uncompressed_size != entry.uncompressed_size || header.codec_id != entry.codec_id ||
            header.flags != entry.flags) {
            return {CoreError::kFormatError, "BLK/BLKX mismatch in block " + std::to_string(index)};
        }
        if (header.codec_id != format::kCodecStore && header.codec_id != format::kCodecDglz) {
            return {CoreError::kCodecError, "unsupported codec in block " + std::to_string(index)};
        }
        if ((entry.flags & format::kBlkfChecksum) != 0) {
            if (header.payload_checksum != entry.checksum) {
                return {CoreError::kFormatError, "BLK/BLKX checksum mismatch in block " + std::to_string(index)};
            }
            if (entry.checksum_alg == 0) {
                return {CoreError::kFormatError, "checksum flag without an algorithm in block " +
                                                     std::to_string(index)};
            }
            // Only CRC32C is implemented; 2..4 are reserved in v1 and unknown
            // values are treated the same way (FORMAT.md §12).
            archive.checksum_supported[static_cast<std::size_t>(index)] = entry.checksum_alg == 1;
        }
        previous_end = entry.offset + format::kBlockHeaderSize + entry.compressed_size;
    }

    std::vector<std::uint64_t> block_sizes;
    block_sizes.reserve(archive.blocks.size());
    for (const format::BlockIndexEntry& block : archive.blocks) {
        block_sizes.push_back(block.uncompressed_size);
    }
    const format::FormatError extents = format::validate_toc_against_blocks(archive.toc, block_sizes);
    if (extents != format::FormatError::kOk) {
        return format_status(extents, "TOC extents");
    }
    return {};
}

// Reads the DGLZ parameters from the TOC codec table (FORMAT.md §8.3). The
// table is authoritative for decoding; when it has no DGLZ entry the codec v1
// defaults are used. Only codecs that are actually used fail later; an unknown
// id in the table is allowed here.
Result<void> configure_codecs(OpenedArchive& archive) {
    archive.dglz_params = codec::dglz::CodecParams{};
    archive.dglz_config = codec::dglz::Config{};
    archive.has_dglz_params = false;

    for (const format::CodecInfo& codec : archive.toc.codecs) {
        if (codec.codec_id != format::kCodecDglz) {
            continue;
        }
        codec::dglz::CodecParams params;
        const codec::dglz::Status status = codec::dglz::decode_params(codec.params, params);
        if (status != codec::dglz::Status::kOk) {
            return codec_status(status, "DGLZ codec table entry");
        }
        archive.dglz_params = params;
        archive.has_dglz_params = true;
        archive.dglz_config.lanes = params.lanes;
        archive.dglz_config.segment_shift = params.segment_shift;
        // window 0 means "no extra limit": use the codec's physical maximum.
        archive.dglz_config.max_window =
            params.window == 0 ? codec::dglz::Config{}.max_window : params.window;
    }
    return {};
}

std::int64_t add_saturating(std::int64_t left, std::int64_t right) noexcept {    if (right > 0 && left > std::numeric_limits<std::int64_t>::max() - right) {
        return std::numeric_limits<std::int64_t>::max();
    }
    if (right < 0 && left < std::numeric_limits<std::int64_t>::min() - right) {
        return std::numeric_limits<std::int64_t>::min();
    }
    return left + right;
}

}  // namespace

namespace detail {

Result<OpenedArchive> open_archive(const std::filesystem::path& path) {
    OpenedArchive archive;
    archive.stream.open(path, std::ios::binary);
    if (!archive.stream) {
        return {CoreError::kIoError, "cannot open '" + path_to_utf8(path) + "'"};
    }
    archive.stream.seekg(0, std::ios::end);
    const std::streamoff end = archive.stream.tellg();
    if (end < 0) {
        return {CoreError::kIoError, "cannot determine the archive size"};
    }
    archive.file_size = static_cast<std::uint64_t>(end);

    if (archive.file_size < format::kFileHeaderSize) {
        return {CoreError::kFormatError, "file is shorter than the file header"};
    }
    {
        std::array<std::byte, format::kFileHeaderSize> header_bytes{};
        if (!read_at(archive.stream, 0, header_bytes)) {
            return {CoreError::kIoError, "read file header"};
        }
        const format::Result<format::FileHeader> header = format::decode_file_header(header_bytes);
        if (!header.ok()) {
            return format_status(header.error(), "file header");
        }
        archive.header = header.value();
    }

    std::uint64_t footer_offset = 0;
    {
        const Result<FooterLocation> footer = read_footer(archive.stream, archive.file_size);
        if (!footer.ok()) {
            return footer.status();
        }
        archive.footer = footer.value().footer;
        footer_offset = footer.value().offset;
        if (footer_offset + format::kFooterSize != archive.file_size) {
            return {CoreError::kFormatError, "data after the footer"};
        }
    }
    if (archive.footer.flags != static_cast<std::uint32_t>(archive.header.flags_required)) {
        return {CoreError::kFormatError, "footer flags do not match the header"};
    }
    if (archive.footer.toc_offset < format::kFileHeaderSize) {
        return {CoreError::kFormatError, "TOC offset out of range"};
    }

    std::uint64_t content_start = format::kFileHeaderSize;

    // TOC first: it carries the codec table that parameterises every later
    // payload. The TOC chunk itself can only be decoded with the defaults
    // (a compressed TOC cannot describe its own codec parameters).
    const Result<ChunkData> toc_chunk =
        read_chunk_at(archive.stream, archive.file_size, archive.footer.toc_offset, true);
    if (!toc_chunk.ok()) {
        return toc_chunk.status();
    }
    if (toc_chunk.value().header.type != format::kChunkToc) {
        return {CoreError::kFormatError, "TOC chunk expected at toc_offset"};
    }
    if (toc_chunk.value().header.version != 1) {
        return {CoreError::kFormatError, "unsupported TOC version"};
    }
    if (toc_chunk.value().header.stored_size != archive.footer.toc_size) {
        return {CoreError::kFormatError, "TOC size does not match the footer"};
    }
    {
        const format::Result<format::Toc> toc = format::decode_toc(toc_chunk.value().payload);
        if (!toc.ok()) {
            return format_status(toc.error(), "TOC");
        }
        archive.toc = toc.value();
    }
    std::uint64_t tail_cursor = toc_chunk.value().next_offset;

    if (const Result<void> codecs = configure_codecs(archive); !codecs.ok()) {
        return codecs.status();
    }

    // META sits right after the header; it may be compressed with parameters
    // from the TOC table, so it is decoded once the table is known.
    if (archive.header.has_meta()) {
        const Result<ChunkData> meta = read_chunk_at(archive.stream, archive.file_size,
                                                    format::kFileHeaderSize, true, archive.dglz_config);
        if (!meta.ok()) {
            return meta.status();
        }
        if (meta.value().header.type != format::kChunkMeta) {
            return {CoreError::kFormatError, "META chunk expected at header_size"};
        }
        if (meta.value().header.version != 1) {
            return {CoreError::kFormatError, "unsupported META version"};
        }
        const format::Result<format::MetaInfo> decoded = format::decode_meta(meta.value().payload);
        if (!decoded.ok()) {
            return format_status(decoded.error(), "META");
        }
        archive.meta = decoded.value();
        archive.has_meta = true;
        content_start = meta.value().next_offset;
    }

    if (archive.footer.blkx_offset != format::kNoOffset) {
        if (archive.footer.blkx_offset < tail_cursor) {
            return {CoreError::kFormatError, "BLKX overlaps the TOC"};
        }
        const Result<ChunkData> blkx =
            read_chunk_at(archive.stream, archive.file_size, archive.footer.blkx_offset, false);
        if (!blkx.ok()) {
            return blkx.status();
        }
        if (blkx.value().header.type != format::kChunkBlkx) {
            return {CoreError::kFormatError, "BLKX chunk expected at blkx_offset"};
        }
        if (blkx.value().header.version != 1) {
            return {CoreError::kFormatError, "unsupported BLKX version"};
        }
        if (blkx.value().header.stored_size != archive.footer.blkx_size) {
            return {CoreError::kFormatError, "BLKX size does not match the footer"};
        }
        if (blkx.value().header.payload_size % format::kBlockIndexEntrySize != 0) {
            return {CoreError::kFormatError, "BLKX payload is not a multiple of 32 bytes"};
        }
        const std::uint64_t count = blkx.value().header.payload_size / format::kBlockIndexEntrySize;
        if (archive.header.block_count != format::kNoOffset && archive.header.block_count != count) {
            return {CoreError::kFormatError, "block count does not match the header"};
        }
        if (count > format::kMaxBlockCount) {
            return {CoreError::kFormatError, "too many blocks"};
        }
        const format::Result<std::vector<format::BlockIndexEntry>> index =
            format::decode_block_index(blkx.value().payload, count);
        if (!index.ok()) {
            return format_status(index.error(), "BLKX");
        }
        archive.blocks = index.value();
        tail_cursor = blkx.value().next_offset;
    } else if (archive.header.block_count != format::kNoOffset && archive.header.block_count != 0) {
        return {CoreError::kFormatError, "BLKX is required when the archive has blocks"};
    }

    if (archive.footer.pathx_offset != format::kNoOffset) {
        if (archive.footer.pathx_offset < tail_cursor) {
            return {CoreError::kFormatError, "PATHX overlaps the previous chunk"};
        }
        const Result<ChunkData> pathx = read_chunk_at(archive.stream, archive.file_size,
                                                     archive.footer.pathx_offset, true,
                                                     archive.dglz_config);
        if (!pathx.ok()) {
            return pathx.status();
        }
        if (pathx.value().header.type != format::kChunkPathx) {
            return {CoreError::kFormatError, "PATHX chunk expected at pathx_offset"};
        }
        if (pathx.value().header.version != 1) {
            return {CoreError::kFormatError, "unsupported PATHX version"};
        }
        if (pathx.value().header.stored_size != archive.footer.pathx_size) {
            return {CoreError::kFormatError, "PATHX size does not match the footer"};
        }
        tail_cursor = pathx.value().next_offset;
    }

    if (tail_cursor > footer_offset) {
        return {CoreError::kFormatError, "tail chunks overlap the footer"};
    }

    if (const Result<void> blocks = validate_blocks(archive, content_start); !blocks.ok()) {
        return blocks.status();
    }

    return std::move(archive);
}

Result<std::vector<std::byte>> load_block(OpenedArchive& archive, std::uint64_t index) {
    if (index >= archive.blocks.size()) {
        return {CoreError::kFormatError, "block index " + std::to_string(index) + " out of range"};
    }
    const format::BlockIndexEntry& entry = archive.blocks[static_cast<std::size_t>(index)];

    std::vector<std::byte> payload(entry.compressed_size);
    if (!read_at(archive.stream, entry.offset + format::kBlockHeaderSize, payload)) {
        return {CoreError::kIoError, "read block " + std::to_string(index)};
    }

    std::vector<std::byte> data;
    if (entry.codec_id == format::kCodecStore) {
        if (entry.compressed_size != entry.uncompressed_size) {
            return {CoreError::kFormatError, "STORE block size mismatch in block " + std::to_string(index)};
        }
        data = std::move(payload);
    } else if (entry.codec_id == format::kCodecDglz) {
        const codec::dglz::Result decompressed =
            codec::dglz::decompress(payload, entry.uncompressed_size, archive.dglz_config);
        if (!decompressed.ok()) {
            return codec_status(decompressed.status, "decompress block " + std::to_string(index));
        }
        data = std::move(decompressed.bytes);
        if (data.size() != entry.uncompressed_size) {
            return {CoreError::kFormatError, "decompressed size mismatch in block " + std::to_string(index)};
        }
    } else {
        return {CoreError::kCodecError, "unsupported codec in block " + std::to_string(index)};
    }

    if ((entry.flags & format::kBlkfChecksum) != 0 && entry.checksum_alg == 1) {
        if (static_cast<std::uint64_t>(util::crc32c(data)) != entry.checksum) {
            return {CoreError::kChecksumMismatch, "block " + std::to_string(index) + " checksum mismatch"};
        }
    }
    return data;
}

std::vector<std::string> entry_paths(const format::Toc& toc) {
    std::vector<std::string> paths(toc.entries.size());
    for (std::size_t index = 0; index < toc.entries.size(); ++index) {
        const format::TocEntry& entry = toc.entries[index];
        const std::string name(reinterpret_cast<const char*>(entry.name.data()), entry.name.size());
        if (entry.parent) {
            paths[index] = paths[static_cast<std::size_t>(*entry.parent)] + '/' + name;
        } else {
            paths[index] = name;
        }
    }
    return paths;
}

std::int64_t absolute_mtime(const format::Toc& toc, const format::TocEntry& entry) noexcept {
    return entry.mtime ? add_saturating(toc.time_base, *entry.mtime) : 0;
}

}  // namespace detail

Result<std::vector<EntryInfo>> list_archive(const std::filesystem::path& archive) {
    Result<detail::OpenedArchive> opened = detail::open_archive(archive);
    if (!opened.ok()) {
        return opened.status();
    }
    const detail::OpenedArchive& source = opened.value();

    const std::vector<std::string> paths = detail::entry_paths(source.toc);
    std::vector<EntryInfo> entries;
    entries.reserve(source.toc.entries.size());
    for (std::size_t index = 0; index < source.toc.entries.size(); ++index) {
        const format::TocEntry& entry = source.toc.entries[index];
        EntryInfo info;
        info.path = paths[index];
        info.type = static_cast<std::uint8_t>(entry.type);
        info.size = entry.size.value_or(0);
        info.mtime_ns = detail::absolute_mtime(source.toc, entry);
        info.mode = entry.mode.value_or(0);
        info.dos_attr = entry.dos_attr.value_or(0);
        if (entry.extents) {
            for (const format::Extent& extent : *entry.extents) {
                const format::BlockIndexEntry& block = source.blocks[static_cast<std::size_t>(extent.block)];
                if (block.uncompressed_size == 0) {
                    continue;
                }
                info.compressed +=
                    (extent.length * block.compressed_size + block.uncompressed_size - 1) /
                    block.uncompressed_size;
            }
        }
        entries.push_back(std::move(info));
    }
    return entries;
}

Result<ArchiveInfo> inspect_archive(const std::filesystem::path& archive) {
    Result<detail::OpenedArchive> opened = detail::open_archive(archive);
    if (!opened.ok()) {
        return opened.status();
    }
    const detail::OpenedArchive& source = opened.value();

    ArchiveInfo info;
    info.format_version = source.header.format_version;
    info.min_reader_version = source.header.min_reader_version;
    info.block_alignment = source.header.block_alignment;
    info.default_block_size = source.header.default_block_size;
    info.solid = (source.header.flags_optional & format::kHdrfSolid) != 0;
    info.streamed = source.header.streamed();
    info.block_count = source.blocks.size();
    info.entry_count = source.toc.entries.size();

    if (source.has_meta) {
        const format::MetaInfo& meta = source.meta;
        const auto to_text = [](const std::vector<std::byte>& bytes) {
            return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        };
        if (meta.creator_name) {
            info.creator_name = to_text(*meta.creator_name);
        }
        if (meta.creator_version) {
            info.creator_version = to_text(*meta.creator_version);
        }
        if (meta.compression_mode) {
            info.compression_mode = to_text(*meta.compression_mode);
        }
        info.os = meta.os;
        info.created_ns = meta.created_ns;
    }

    for (const format::TocEntry& entry : source.toc.entries) {
        switch (entry.type) {
            case format::EntryType::kFile:
                ++info.file_count;
                if (entry.size) {
                    info.total_size_original += *entry.size;
                }
                break;
            case format::EntryType::kDir:
                ++info.dir_count;
                break;
            default:
                ++info.other_count;
                break;
        }
    }
    for (const format::BlockIndexEntry& block : source.blocks) {
        info.total_size_payload += block.compressed_size;
    }
    for (const format::CodecInfo& codec : source.toc.codecs) {
        CodecSummary summary;
        summary.codec_id = codec.codec_id;
        summary.name.assign(reinterpret_cast<const char*>(codec.name.data()), codec.name.size());
        summary.params = codec.params;
        if (!codec.params.empty()) {
            summary.version = std::to_integer<std::uint8_t>(codec.params[0]);
        }
        info.codecs.push_back(std::move(summary));
    }
    return info;
}

}  // namespace digamma::core
