#include "digamma/core/reader.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "digamma/format/constants.hpp"
#include "digamma/format/reader.hpp"
#include "digamma/util/crc32c.hpp"
#include "archive_internal.hpp"
#include "codec_registry.hpp"
#include "error_map.hpp"
#include "path_util.hpp"

namespace digamma::core {
namespace {

using detail::CodecContext;
using detail::CodecTable;
using detail::CodecTableEntry;
using detail::decompress_codec;
using detail::format_status;
using detail::OpenedArchive;
using detail::validate_codec_table_entry;

// Bridges the format reader's codec-agnostic chunk decoder to the core codec
// registry. Dispatch policy (which codec, which parameters) stays in core.
class RegistryChunkDecoder final : public format::ChunkDecoder {
public:
    explicit RegistryChunkDecoder(CodecContext context) : context_(context) {}

    [[nodiscard]] format::Result<std::vector<std::byte>> decode(
        std::uint16_t codec_id, std::span<const std::byte> bitstream, std::uint64_t uncompressed_size,
        std::span<const format::CodecInfo> codec_table) const override {
        // The format reader calls this from a noexcept open(): an allocation
        // failure must not escape as an exception, or the process terminates.
        try {
            if (uncompressed_size > std::numeric_limits<std::uint32_t>::max()) {
                last_status_ = Status(CoreError::kTooLarge, "codec payload is too large");
                return format::FormatError::kCodecError;
            }
            CodecTable table;
            for (const format::CodecInfo& codec : codec_table) {
                CodecTableEntry entry;
                entry.codec_id = codec.codec_id;
                entry.name.assign(reinterpret_cast<const char*>(codec.name.data()), codec.name.size());
                entry.params = codec.params;
                table.entries.push_back(std::move(entry));
            }
            std::vector<std::byte> out;
            const Status status = decompress_codec(codec_id, bitstream,
                                                   static_cast<std::uint32_t>(uncompressed_size),
                                                   table, out, context_);
            if (!status.ok()) {
                last_status_ = status;
                return status.code() == CoreError::kUnsupportedEntry
                           ? format::FormatError::kUnsupportedCodec
                           : format::FormatError::kCodecError;
            }
            return out;
        } catch (const std::bad_alloc&) {
            // A message-less status keeps the handler itself allocation-free.
            last_status_ = Status(CoreError::kOutOfMemory);
            return format::FormatError::kCodecError;
        }
    }

    [[nodiscard]] const Status& last_status() const noexcept { return last_status_; }

private:
    CodecContext context_;
    mutable Status last_status_;
};

std::int64_t add_saturating(std::int64_t left, std::int64_t right) noexcept {
    if (right > 0 && left > std::numeric_limits<std::int64_t>::max() - right) {
        return std::numeric_limits<std::int64_t>::max();
    }
    if (right < 0 && left < std::numeric_limits<std::int64_t>::min() - right) {
        return std::numeric_limits<std::int64_t>::min();
    }
    return left + right;
}

}  // namespace

namespace detail {

Result<OpenedArchive> open_archive(const std::filesystem::path& path, const CodecContext& context) {
    RegistryChunkDecoder decoder(context);
    format::Result<format::ArchiveReader> opened = format::ArchiveReader::open_file(path, decoder);
    if (!opened.ok()) {
        if ((opened.error() == format::FormatError::kUnsupportedCodec ||
             opened.error() == format::FormatError::kCodecError) &&
            !decoder.last_status().ok()) {
            return decoder.last_status();
        }
        if (opened.error() == format::FormatError::kIoError) {
            return {CoreError::kIoError, "cannot read '" + path_to_utf8(path) + "'"};
        }
        return format_status(opened.error());
    }

    OpenedArchive archive;
    archive.reader = std::move(opened.value());
    archive.header = archive.reader.header();
    archive.footer = archive.reader.footer();
    archive.toc = archive.reader.toc();
    archive.meta = archive.reader.meta();
    archive.has_meta = archive.reader.has_meta();
    archive.codec_context = context;
    archive.blocks.reserve(archive.reader.blocks().size());
    archive.checksum_supported.reserve(archive.reader.blocks().size());
    for (const format::BlockInfo& block : archive.reader.blocks()) {
        archive.blocks.push_back(block.index);
        archive.checksum_supported.push_back(block.checksum_supported);
    }

    // Codec-table validation is a core policy and stays here.
    archive.codec_table = CodecTable{};
    for (const format::CodecInfo& codec : archive.toc.codecs) {
        CodecTableEntry entry;
        entry.codec_id = codec.codec_id;
        entry.name.assign(reinterpret_cast<const char*>(codec.name.data()), codec.name.size());
        entry.params = codec.params;
        if (const Status status = validate_codec_table_entry(codec.codec_id, codec.params); !status.ok()) {
            return status;
        }
        archive.codec_table.entries.push_back(std::move(entry));
    }

    return std::move(archive);
}

Result<std::vector<std::byte>> load_block(OpenedArchive& archive, std::uint64_t index) {
    // The core API reports failures through Status, never exceptions: an
    // allocation failure while unpacking (STORE assign, DGLZ2 resize, ...)
    // becomes kOutOfMemory like in the chunk decoder.
    try {
        if (index >= archive.blocks.size()) {
            return {CoreError::kFormatError, "block index " + std::to_string(index) + " out of range"};
        }
        const format::BlockIndexEntry& entry = archive.blocks[static_cast<std::size_t>(index)];

        // The format reader owns one seekable byte source: serialise the I/O,
        // then decompress outside the lock in parallel.
        format::Result<std::vector<std::byte>> payload = [&archive, index] {
            std::unique_lock<std::mutex> io_lock;
            if (archive.read_mutex) {
                io_lock = std::unique_lock<std::mutex>(*archive.read_mutex);
            }
            return archive.reader.read_block_payload(index);
        }();
        if (!payload.ok()) {
            // Reading the payload touches the filesystem: keep an I/O failure an
            // I/O error instead of degrading it to a format error.
            if (payload.error() == format::FormatError::kIoError) {
                return {CoreError::kIoError, "cannot read block " + std::to_string(index)};
            }
            return format_status(payload.error(), "block " + std::to_string(index));
        }

        std::vector<std::byte> data;
        const Status status = decompress_codec(entry.codec_id, payload.value(),
                                               entry.uncompressed_size, archive.codec_table, data,
                                               archive.codec_context);
        if (!status.ok()) {
            return status;
        }
        if (data.size() != entry.uncompressed_size) {
            return {CoreError::kFormatError,
                    "decompressed size mismatch in block " + std::to_string(index)};
        }

        if ((entry.flags & format::kBlkfChecksum) != 0 && entry.checksum_alg == 1) {
            if (static_cast<std::uint64_t>(util::crc32c(data)) != entry.checksum) {
                return {CoreError::kChecksumMismatch,
                        "block " + std::to_string(index) + " checksum mismatch"};
            }
        }
        return data;
    } catch (const std::bad_alloc&) {
        // No message: building one could allocate again while memory is short.
        return {CoreError::kOutOfMemory};
    }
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
