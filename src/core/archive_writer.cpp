#include "digamma/core/writer.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <map>
#include <memory>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "digamma/format/block.hpp"
#include "digamma/format/chunk.hpp"
#include "digamma/format/constants.hpp"
#include "digamma/format/file_header.hpp"
#include "digamma/format/footer.hpp"
#include "digamma/format/metadata.hpp"
#include "digamma/format/toc.hpp"
#include "digamma/fs/file_io.hpp"
#include "digamma/fs/path.hpp"
#include "digamma/fs/walk.hpp"
#include "digamma/util/crc32c.hpp"
#include "digamma/version.hpp"
#include "archive_internal.hpp"
#include "codec_registry.hpp"
#include "error_map.hpp"
#include "path_stat.hpp"
#include "path_util.hpp"

namespace digamma::core {
namespace {

using detail::codec_status;
using detail::CodecEntry;
using detail::find_codec;
using detail::format_status;
using detail::io_status;
using format::align_up;

constexpr std::uint64_t kNoParent = UINT64_MAX;

// ---------------------------------------------------------------------------
// Source tree collected from the input items
// ---------------------------------------------------------------------------

struct SourceNode {
    std::string rel;        // archive path, '/'-separated, includes the item name
    std::string fs_path;    // UTF-8 path on disk
    bool is_dir = false;
    std::uint64_t size = 0;
    std::int64_t mtime_ns = 0;
    std::uint32_t attributes = 0;
    std::uint64_t parent = kNoParent;  // index in the node vector
    std::uint64_t toc_index = 0;
    std::vector<std::uint64_t> children;
};

std::string name_of(std::string_view rel) {
    const std::size_t slash = rel.rfind('/');
    return std::string(slash == std::string_view::npos ? rel : rel.substr(slash + 1));
}

std::string parent_of(std::string_view rel) {
    const std::size_t slash = rel.rfind('/');
    return slash == std::string_view::npos ? std::string() : std::string(rel.substr(0, slash));
}

struct SourceTree {
    std::vector<SourceNode> nodes;
    std::map<std::string, std::uint64_t> by_path;
};

Result<void> add_node(SourceTree& tree, SourceNode node) {
    const auto [position, inserted] = tree.by_path.emplace(node.rel, tree.nodes.size());
    if (!inserted) {
        const SourceNode& previous = tree.nodes[position->second];
        return {CoreError::kDuplicateEntry,
                "duplicate archive path '" + node.rel + "' (from '" + previous.fs_path + "' and '" + node.fs_path + "')"};
    }
    tree.nodes.push_back(std::move(node));
    return {};
}

Result<void> collect_tree(std::span<const std::filesystem::path> items, SourceTree& tree) {
    for (const std::filesystem::path& item : items) {
        std::string utf8 = fs::normalize_separators(detail::path_to_utf8(item));
        while (utf8.size() > 1 && utf8.back() == '/') {
            utf8.pop_back();
        }
        if (utf8.empty()) {
            return {CoreError::kInvalidArgument, "empty input item"};
        }
        const std::string basename = name_of(utf8);
        if (basename.empty() || basename == "." || basename == "..") {
            return {CoreError::kInvalidArgument, "input item has no usable name: '" + utf8 + "'"};
        }

        const detail::PathStat stat = detail::stat_path(utf8);
        if (!stat.exists) {
            return {CoreError::kNotFound, "input not found: '" + utf8 + "'"};
        }
        if (stat.is_symlink) {
            return {CoreError::kUnsupportedEntry, "symbolic links are not supported in v1: '" + utf8 + "'"};
        }

        SourceNode root;
        root.rel = basename;
        root.fs_path = utf8;
        root.is_dir = stat.is_dir;
        root.size = stat.size;
        root.mtime_ns = stat.mtime_ns;
        root.attributes = stat.attributes;
        if (const Result<void> added = add_node(tree, std::move(root)); !added.ok()) {
            return added;
        }

        if (!stat.is_dir) {
            continue;
        }

        const fs::WalkResult walk = fs::walk_directory(utf8, true);
        if (!walk.errors.empty()) {
            return io_status(walk.errors.front().status, "walk '" + walk.errors.front().path + "'");
        }
        for (const fs::DirEntry& entry : walk.entries) {
            if (entry.is_symlink) {
                return {CoreError::kUnsupportedEntry, "symbolic links are not supported in v1: '" + entry.path + "'"};
            }
            // walk returns paths prefixed with the item path: strip it and
            // re-attach the item's own name.
            if (entry.path.compare(0, utf8.size(), utf8) != 0) {
                return {CoreError::kInvalidArgument,
                        "walk returned an unexpected path '" + entry.path + "'"};
            }
            std::string rel = basename;
            if (entry.path.size() > utf8.size()) {
                rel += entry.path.substr(utf8.size());
            }
            SourceNode child;
            child.rel = std::move(rel);
            child.fs_path = entry.path;
            child.is_dir = entry.is_dir;
            child.size = entry.size;
            child.mtime_ns = entry.mtime_ns;
            child.attributes = entry.attributes;
            if (const Result<void> added = add_node(tree, std::move(child)); !added.ok()) {
                return added;
            }
        }
    }

    // Link every node to its parent directory.
    for (std::uint64_t index = 0; index < tree.nodes.size(); ++index) {
        const std::string parent = parent_of(tree.nodes[index].rel);
        if (parent.empty()) {
            continue;
        }
        const auto found = tree.by_path.find(parent);
        if (found == tree.by_path.end()) {
            return {CoreError::kInvalidArgument, "missing parent directory for '" + tree.nodes[index].rel + "'"};
        }
        tree.nodes[index].parent = found->second;
        tree.nodes[found->second].children.push_back(index);
    }

    // Deterministic order: directories first, then by name (byte order).
    for (SourceNode& node : tree.nodes) {
        std::sort(node.children.begin(), node.children.end(), [&tree](std::uint64_t left, std::uint64_t right) {
            const SourceNode& a = tree.nodes[left];
            const SourceNode& b = tree.nodes[right];
            if (a.is_dir != b.is_dir) {
                return a.is_dir;
            }
            return name_of(a.rel) < name_of(b.rel);
        });
    }
    return {};
}

// Pre-order emission into the TOC. Records the node order for the packing pass.
void emit_entry(std::uint64_t node_index, SourceTree& tree, format::Toc& toc,
                std::vector<std::uint64_t>& order) {
    SourceNode& node = tree.nodes[node_index];
    order.push_back(node_index);

    format::TocEntry entry;
    entry.type = node.is_dir ? format::EntryType::kDir : format::EntryType::kFile;
    const std::string name = name_of(node.rel);
    entry.name.assign(reinterpret_cast<const std::byte*>(name.data()),
                      reinterpret_cast<const std::byte*>(name.data()) + name.size());
    entry.name_encoding = 0;  // UTF-8
    if (node.parent != kNoParent) {
        entry.parent = tree.nodes[node.parent].toc_index;
    }
    entry.mtime = node.mtime_ns;
    constexpr std::uint32_t kReadOnlyAttribute = 0x1;  // DOS FILE_ATTRIBUTE_READONLY
    entry.mode = node.is_dir ? 0755u : ((node.attributes & kReadOnlyAttribute) != 0 ? 0444u : 0644u);
    entry.dos_attr = node.attributes;
    if (!node.is_dir) {
        entry.size = 0;
        entry.extents = std::vector<format::Extent>{};
    }

    node.toc_index = toc.entries.size();
    toc.entries.push_back(std::move(entry));

    for (const std::uint64_t child : node.children) {
        emit_entry(child, tree, toc, order);
    }
}

// ---------------------------------------------------------------------------
// Sequential output helpers
// ---------------------------------------------------------------------------

bool write_bytes(std::ofstream& out, std::span<const std::byte> data) {
    if (data.empty()) {
        return true;
    }
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(out);
}

bool write_zeros(std::ofstream& out, std::uint64_t count) {
    static constexpr std::array<std::byte, 4096> kZeros{};
    while (count > 0) {
        const std::size_t chunk =
            static_cast<std::size_t>(std::min<std::uint64_t>(count, kZeros.size()));
        if (!write_bytes(out, std::span<const std::byte>(kZeros).first(chunk))) {
            return false;
        }
        count -= chunk;
    }
    return true;
}

void add_extent(std::vector<format::Extent>& extents, std::uint64_t block, std::uint64_t offset,
                std::uint64_t length) {
    if (!extents.empty()) {
        format::Extent& last = extents.back();
        if (last.block == block && last.offset_in_block + last.length == offset) {
            last.length += length;  // contiguous run: merge
            return;
        }
    }
    extents.push_back(format::Extent{block, offset, length});
}

// ---------------------------------------------------------------------------
// Solid block assembly
// ---------------------------------------------------------------------------

class SolidWriter {
public:
    SolidWriter(std::ofstream& out, std::uint64_t& offset, const AddOptions& options,
                std::uint64_t files_total, std::uint64_t bytes_total)
        : out_(out),
          offset_(offset),
          options_(options),
          files_total_(files_total),
          bytes_total_(bytes_total) {
        buffer_.reserve(options.block_size);
    }

    Result<void> append(std::span<const std::byte> data, std::vector<format::Extent>& extents) {
        std::size_t position = 0;
        while (position < data.size()) {
            if (detail::is_cancelled(options_.cancel)) {
                return {CoreError::kInterrupted, "archive creation cancelled"};
            }
            if (buffer_.size() == options_.block_size) {
                if (const Result<void> flushed = flush(); !flushed.ok()) {
                    return flushed;
                }
            }
            const std::size_t available = options_.block_size - buffer_.size();
            const std::size_t take = std::min(available, data.size() - position);
            const std::uint64_t block = block_entries_.size();
            const std::uint64_t in_block = buffer_.size();
            buffer_.insert(buffer_.end(), data.begin() + static_cast<std::ptrdiff_t>(position),
                           data.begin() + static_cast<std::ptrdiff_t>(position + take));
            add_extent(extents, block, in_block, take);
            packed_bytes_ += take;
            position += take;
        }
        return {};
    }

    // Called once per packed file, before the next file starts.
    void note_file_done() { ++files_done_; }

    Result<void> finish() {
        if (!buffer_.empty()) {
            return flush();
        }
        return {};
    }

    [[nodiscard]] const std::vector<format::BlockIndexEntry>& block_entries() const noexcept {
        return block_entries_;
    }

    [[nodiscard]] std::uint64_t packed_bytes() const noexcept { return packed_bytes_; }

private:
    Result<void> flush() {
        if (detail::is_cancelled(options_.cancel)) {
            return {CoreError::kInterrupted, "archive creation cancelled"};
        }

        const std::uint32_t uncompressed = static_cast<std::uint32_t>(buffer_.size());
        const std::uint32_t checksum = util::crc32c(buffer_);

        std::uint16_t codec_id = format::kCodecStore;
        std::uint16_t flags = format::kBlkfChecksum;
        std::span<const std::byte> payload = buffer_;
        // Kept alive until the payload is written: `payload` may point into it.
        std::vector<std::byte> compressed;
        // Empty keeps the historical default (DGLZ v1). STORE never invokes a
        // compressor, whatever the compression policy says.
        const std::uint16_t requested_codec = options_.codec.value_or(format::kCodecDglz);
        if (options_.compression != Compression::kStore &&
            requested_codec != format::kCodecStore) {
            const CodecEntry* codec = find_codec(requested_codec);
            if (codec == nullptr || codec->compress == nullptr) {
                return {CoreError::kUnsupportedEntry,
                        "compression codec " + std::to_string(requested_codec) +
                            " is not available in this build"};
            }
            const Status status =
                codec->compress(buffer_, options_.compression == Compression::kMax, compressed);
            if (!status.ok()) {
                return status;
            }
            // kAuto / kFast / kMax all keep the compressed payload only when
            // it is strictly smaller; otherwise the block is stored.
            if (compressed.size() < buffer_.size()) {
                codec_id = codec->id;
                flags |= format::kBlkfCompressed;
                payload = compressed;
            }
        }

        const std::uint64_t start = align_up(offset_, format::kDefaultBlockAlignment);
        if (!write_zeros(out_, start - offset_)) {
            return {CoreError::kIoError, "write block padding"};
        }

        format::BlockHeader header;
        header.block_index = static_cast<std::uint32_t>(block_entries_.size());
        header.compressed_size = static_cast<std::uint32_t>(payload.size());
        header.uncompressed_size = uncompressed;
        header.codec_id = codec_id;
        header.flags = flags;
        header.payload_checksum = checksum;

        std::array<std::byte, format::kBlockHeaderSize> header_bytes{};
        if (format::encode_block_header(header, header_bytes) != format::FormatError::kOk) {
            return {CoreError::kFormatError, "cannot encode a block header"};
        }
        if (!write_bytes(out_, header_bytes) || !write_bytes(out_, payload)) {
            return {CoreError::kIoError, "write block"};
        }

        format::BlockIndexEntry entry;
        entry.offset = start;
        entry.compressed_size = header.compressed_size;
        entry.uncompressed_size = uncompressed;
        entry.codec_id = codec_id;
        entry.flags = flags;
        entry.checksum_alg = 1;  // CRC32C of the uncompressed payload
        entry.checksum = checksum;
        block_entries_.push_back(entry);

        offset_ = start + format::kBlockHeaderSize + payload.size();
        buffer_.clear();

        ProgressEvent event;
        event.phase = ProgressPhase::kPack;
        event.entries_done = files_done_;
        event.entries_total = files_total_;
        event.bytes_done = packed_bytes_;
        event.bytes_total = bytes_total_;
        event.block_index = block_entries_.size() - 1;
        detail::report_progress(options_.progress, event);
        return {};
    }

    std::ofstream& out_;
    std::uint64_t& offset_;
    const AddOptions& options_;
    std::uint64_t files_total_ = 0;
    std::uint64_t files_done_ = 0;
    std::uint64_t bytes_total_ = 0;
    std::uint64_t packed_bytes_ = 0;
    std::vector<std::byte> buffer_;
    std::vector<format::BlockIndexEntry> block_entries_;
};

// ---------------------------------------------------------------------------
// Metadata helpers
// ---------------------------------------------------------------------------

std::vector<std::byte> text_bytes(std::string_view text) {
    std::vector<std::byte> out;
    out.reserve(text.size());
    for (const char character : text) {
        out.push_back(static_cast<std::byte>(static_cast<unsigned char>(character)));
    }
    return out;
}

std::int64_t now_ns() {
    using namespace std::chrono;
    const auto since_epoch = system_clock::now().time_since_epoch();
    return duration_cast<nanoseconds>(since_epoch).count();
}

}  // namespace

Result<void> create_archive(const std::filesystem::path& archive,
                            std::span<const std::filesystem::path> items,
                            const AddOptions& options) try {
    // Resolve the resource limits for the whole operation (RAII: restored on
    // every exit path). The writer itself is CPU-only, so it resolves a CPU
    // snapshot: an explicit GPU selection must not reserve VRAM for work that
    // can never use it.
    const std::unique_ptr<ResourceBackend> resource_backend = make_resource_backend();
    ResourceLimits writer_limits = options.resources;
    writer_limits.device = -1;
    writer_limits.device_uuid.reset();
    const Result<ResourceScope, ResourceError> resource_scope =
        ResourceScope::begin(writer_limits, *resource_backend);
    if (!resource_scope.ok()) {
        return detail::resource_status(resource_scope.error());
    }

    if (options.block_size < format::kMinDefaultBlockSize ||
        options.block_size > format::kMaxDefaultBlockSize || options.block_size % 4096 != 0) {
        return {CoreError::kInvalidArgument,
                "block_size must be a multiple of 4096 in [256 KiB, 256 MiB]"};
    }
    if (options.threads < 1) {
        return {CoreError::kInvalidArgument, "threads must be >= 1"};
    }
    if (options.codec.has_value()) {
        const CodecEntry* codec = find_codec(*options.codec);
        if (codec == nullptr ||
            (*options.codec != format::kCodecStore && codec->compress == nullptr)) {
            return {CoreError::kUnsupportedEntry,
                    "compression codec " + std::to_string(*options.codec) +
                        " is not available for writing in this build"};
        }
    }

    SourceTree tree;
    if (const Result<void> collected = collect_tree(items, tree); !collected.ok()) {
        return collected;
    }

    format::Toc toc;
    std::vector<std::uint64_t> order;
    for (std::uint64_t index = 0; index < tree.nodes.size(); ++index) {
        if (tree.nodes[index].parent != kNoParent) {
            continue;
        }
        emit_entry(index, tree, toc, order);
    }
    if (!toc.entries.empty()) {
        toc.toc_flags = format::kTocfTimes | format::kTocfNamesUtf8;
    }

    const std::string archive_utf8 = detail::path_to_utf8(archive);
    const std::string temp_utf8 = archive_utf8 + ".dgm-tmp-" + detail::unique_suffix();
    const std::filesystem::path temp_path = detail::path_from_utf8(temp_utf8);
    detail::TempFileGuard temp_guard(temp_path);

    std::ofstream out(temp_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return {CoreError::kIoError, "cannot create '" + temp_utf8 + "'"};
    }

    std::uint64_t offset = 0;
    if (!write_zeros(out, format::kFileHeaderSize)) {
        return {CoreError::kIoError, "write header placeholder"};
    }
    offset = format::kFileHeaderSize;

    // META chunk right after the header.
    format::MetaInfo meta;
    meta.creator_name = text_bytes("Digamma");
    meta.creator_version = text_bytes(kVersion);
    meta.created_ns = now_ns();
#ifdef _WIN32
    meta.os = std::uint8_t{1};
#else
    meta.os = std::uint8_t{2};
#endif
    // Informational: STORE when blocks are never compressed, otherwise the
    // preset the compression policy asks for.
    const bool store_blocks =
        options.compression == Compression::kStore ||
        options.codec.value_or(format::kCodecDglz) == format::kCodecStore;
    meta.compression_mode = text_bytes(store_blocks ? "store"
                                                    : options.compression == Compression::kMax
                                                          ? "max"
                                                          : "fast");
    const std::vector<std::byte> meta_chunk =
        format::build_store_chunk(format::kChunkMeta, 1, format::encode_meta(meta));
    if (!write_bytes(out, meta_chunk)) {
        return {CoreError::kIoError, "write META chunk"};
    }
    offset += meta_chunk.size();

    // Blocks: file contents in TOC order.
    std::uint64_t files_total = 0;
    std::uint64_t bytes_total = 0;
    for (const SourceNode& node : tree.nodes) {
        if (!node.is_dir) {
            ++files_total;
            bytes_total += node.size;
        }
    }
    SolidWriter solid(out, offset, options, files_total, bytes_total);
    for (const std::uint64_t node_index : order) {
        SourceNode& node = tree.nodes[node_index];
        if (node.is_dir) {
            continue;
        }
        if (detail::is_cancelled(options.cancel)) {
            return {CoreError::kInterrupted, "archive creation cancelled"};
        }
        format::TocEntry& entry = toc.entries[static_cast<std::size_t>(node.toc_index)];
        std::vector<format::Extent>& extents = *entry.extents;

        fs::IoStatus io;
        fs::FileHandle handle = fs::FileHandle::open_for_read(node.fs_path, io);
        if (!io.ok()) {
            return io_status(io, "open '" + node.fs_path + "'");
        }

        std::array<std::byte, 64 * 1024> buffer{};
        std::uint64_t total = 0;
        for (;;) {
            if (detail::is_cancelled(options.cancel)) {
                return {CoreError::kInterrupted, "archive creation cancelled"};
            }
            const std::size_t received = handle.read(buffer, io);
            if (!io.ok()) {
                return io_status(io, "read '" + node.fs_path + "'");
            }
            if (received == 0) {
                break;
            }
            if (const Result<void> packed = solid.append(std::span(buffer).first(received), extents);
                !packed.ok()) {
                return packed;
            }
            total += received;
        }
        entry.size = total;
        solid.note_file_done();
    }
    if (const Result<void> finished = solid.finish(); !finished.ok()) {
        return finished;
    }

    // Self-describing codec table: one entry per codec that was actually used
    // (STORE is implicit), with its default parameters from the registry.
    // Readers may ignore it; `dgm i` displays it.
    std::vector<std::uint16_t> used_codecs;
    for (const format::BlockIndexEntry& block : solid.block_entries()) {
        if (block.codec_id == format::kCodecStore ||
            std::find(used_codecs.begin(), used_codecs.end(), block.codec_id) != used_codecs.end()) {
            continue;
        }
        used_codecs.push_back(block.codec_id);
    }
    for (const std::uint16_t used : used_codecs) {
        const CodecEntry* codec = find_codec(used);
        if (codec == nullptr || codec->encode_params == nullptr) {
            return {CoreError::kUnsupportedEntry,
                    "cannot describe the parameters of codec " + std::to_string(used)};
        }
        format::CodecInfo entry;
        entry.codec_id = used;
        entry.name = text_bytes(codec->name);
        std::vector<std::byte> params;
        if (const Status encoded =
                codec->encode_params(options.compression == Compression::kMax, params);
            !encoded.ok()) {
            return encoded;
        }
        entry.params = std::move(params);
        toc.codecs.push_back(std::move(entry));
    }

    {
        ProgressEvent event;
        event.phase = ProgressPhase::kPack;
        event.entries_done = files_total;
        event.entries_total = files_total;
        event.bytes_done = solid.packed_bytes();
        event.bytes_total = bytes_total;
        event.block_index = solid.block_entries().size();
        detail::report_progress(options.progress, event);
    }

    const bool has_blocks = !solid.block_entries().empty();
    const std::uint64_t toc_offset =
        has_blocks ? align_up(offset, 8) : align_up(offset, format::kDefaultBlockAlignment);
    if (!write_zeros(out, toc_offset - offset)) {
        return {CoreError::kIoError, "write padding before the TOC"};
    }
    offset = toc_offset;

    const format::Result<std::vector<std::byte>> toc_payload = format::encode_toc(toc);
    if (!toc_payload.ok()) {
        return format_status(toc_payload.error(), "encode TOC");
    }
    const std::vector<std::byte> toc_chunk =
        format::build_store_chunk(format::kChunkToc, 1, toc_payload.value());
    if (!write_bytes(out, toc_chunk)) {
        return {CoreError::kIoError, "write TOC chunk"};
    }
    offset += toc_chunk.size();

    std::uint64_t blkx_offset = format::kNoOffset;
    std::uint32_t blkx_size = 0;
    if (has_blocks) {
        blkx_offset = offset;
        const std::vector<std::byte> blkx_payload =
            format::encode_block_index(solid.block_entries());
        const std::vector<std::byte> blkx_chunk =
            format::build_store_chunk(format::kChunkBlkx, 1, blkx_payload);
        if (!write_bytes(out, blkx_chunk)) {
            return {CoreError::kIoError, "write BLKX chunk"};
        }
        blkx_size = static_cast<std::uint32_t>(blkx_payload.size());
        offset += blkx_chunk.size();
    }

    // Footer: the authoritative description of the layout.
    format::Footer footer;
    footer.archive_size = offset + format::kFooterSize;
    footer.toc_offset = toc_offset;
    footer.blkx_offset = blkx_offset;
    footer.pathx_offset = format::kNoOffset;
    footer.toc_size = static_cast<std::uint32_t>(toc_payload.value().size());
    footer.blkx_size = blkx_size;
    footer.pathx_size = 0;
    footer.flags = 0;

    std::array<std::byte, format::kFooterSize> footer_bytes{};
    if (format::encode_footer(footer, footer_bytes) != format::FormatError::kOk) {
        return {CoreError::kFormatError, "cannot encode the footer"};
    }
    if (!write_bytes(out, footer_bytes)) {
        return {CoreError::kIoError, "write footer"};
    }
    offset += format::kFooterSize;

    // Header: written last because it carries counts and offsets.
    std::uint64_t total_original = 0;
    std::uint64_t total_payload = 0;
    for (const format::TocEntry& entry : toc.entries) {
        if (entry.type == format::EntryType::kFile && entry.size) {
            total_original += *entry.size;
        }
    }
    for (const format::BlockIndexEntry& block : solid.block_entries()) {
        total_payload += block.compressed_size;
    }

    format::FileHeader header;
    header.flags_required = 0;
    header.flags_optional = format::kHdrfMeta | format::kHdrfNamesUtf8 | format::kHdrfSolid |
                            (has_blocks ? format::kHdrfBlkx : 0);
    header.toc_offset = toc_offset;
    header.blkx_offset = blkx_offset;
    header.pathx_offset = format::kNoOffset;
    header.total_size_original = total_original;
    header.total_size_payload = total_payload;
    header.block_count = solid.block_entries().size();
    header.entry_count = toc.entries.size();
    header.block_alignment = format::kDefaultBlockAlignment;
    header.default_block_size = options.block_size;
    header.creator_version = (static_cast<std::uint32_t>(DIGAMMA_VERSION_MAJOR) << 16) |
                             (static_cast<std::uint32_t>(DIGAMMA_VERSION_MINOR) << 8) |
                             static_cast<std::uint32_t>(DIGAMMA_VERSION_PATCH);

    std::array<std::byte, format::kFileHeaderSize> header_bytes{};
    if (format::encode_file_header(header, header_bytes) != format::FormatError::kOk) {
        return {CoreError::kFormatError, "cannot encode the file header"};
    }
    out.seekp(0);
    if (!out) {
        return {CoreError::kIoError, "cannot seek to the header"};
    }
    if (!write_bytes(out, header_bytes)) {
        return {CoreError::kIoError, "write header"};
    }
    out.flush();
    if (!out) {
        return {CoreError::kIoError, "flush archive"};
    }
    out.close();
    if (!out) {
        return {CoreError::kIoError, "close archive"};
    }

    const fs::IoStatus replaced = fs::atomic_replace(temp_utf8, archive_utf8);
    if (!replaced.ok()) {
        return io_status(replaced, "replace '" + archive_utf8 + "'");
    }
    temp_guard.release();
    return {};
} catch (const std::bad_alloc&) {
    // The core API reports failures through Status, never exceptions.
    return {CoreError::kOutOfMemory};
}

}  // namespace digamma::core
