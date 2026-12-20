// Fuzz target: the format reader over an untrusted archive.
//
// The reader is the first thing that touches a file, so it must never crash on
// garbage: every failure has to come back as a FormatError. After a successful
// open() the whole decoded model is walked so the TOC, block index, PATHX and
// META fields are actually read, not just parsed.

#include <cstddef>
#include <cstdint>
#include <span>

#include "digamma/format/reader.hpp"
#include "fuzz_entry.hpp"

extern "C" int FUZZ_ENTRY(const std::uint8_t* data, std::size_t size) {
    if (size == 0) {
        return 0;
    }
    const std::span<const std::byte> archive(reinterpret_cast<const std::byte*>(data), size);
    const digamma::format::Result<digamma::format::ArchiveReader> opened =
        digamma::format::ArchiveReader::open(archive);
    if (!opened.ok()) {
        return 0;
    }
    const digamma::format::ArchiveReader& reader = opened.value();

    std::size_t sink = 0;
    const digamma::format::Toc& toc = reader.toc();
    sink += toc.codecs.size() + toc.entries.size();
    for (const digamma::format::CodecInfo& codec : toc.codecs) {
        sink += codec.name.size() + codec.params.size();
    }
    for (const digamma::format::TocEntry& entry : toc.entries) {
        sink += entry.name.size();
        if (entry.extents.has_value()) {
            for (const digamma::format::Extent& extent : *entry.extents) {
                sink += static_cast<std::size_t>(extent.length) + static_cast<std::size_t>(extent.block);
            }
        }
        if (entry.symlink_target.has_value()) {
            sink += entry.symlink_target->target.size();
        }
        if (entry.extra.has_value()) {
            for (const digamma::format::ExtraField& field : *entry.extra) {
                sink += field.value.size();
            }
        }
    }
    for (const digamma::format::BlockInfo& block : reader.blocks()) {
        sink += block.index.compressed_size + block.index.uncompressed_size;
    }
    if (reader.has_pathx()) {
        for (const digamma::format::PathxEntry& entry : reader.pathx().entries) {
            sink += entry.path.size();
        }
    }
    if (reader.has_meta()) {
        const digamma::format::MetaInfo& meta = reader.meta();
        sink += meta.unknown.size();
        if (meta.creator_name.has_value()) {
            sink += meta.creator_name->size();
        }
        if (meta.comment.has_value()) {
            sink += meta.comment->size();
        }
        if (meta.source_root.has_value()) {
            sink += meta.source_root->bytes.size();
        }
    }
    sink += static_cast<std::size_t>(reader.header().block_count);
    sink += static_cast<std::size_t>(reader.footer().toc_size);
    (void)sink;
    return 0;
}
