#include "digamma/format/metadata.hpp"

#include "digamma/format/serialize.hpp"

namespace digamma::format {
namespace {

using Bytes = std::vector<std::byte>;

}  // namespace

// ---------------------------------------------------------------------------
// PATHX
// ---------------------------------------------------------------------------

std::vector<std::byte> encode_pathx(const Pathx& pathx) {
    BufferWriter writer;
    writer.varint(pathx.entries.size());
    for (const PathxEntry& entry : pathx.entries) {
        writer.varint(entry.entry_index);
        writer.varint(entry.path.size());
        writer.bytes(entry.path);
    }
    return writer.take();
}

Result<Pathx> decode_pathx(std::span<const std::byte> payload, uint64_t entry_count) noexcept {
    BufferReader reader(payload);
    const std::optional<uint64_t> count = reader.varint();
    if (!count) {
        return FormatError::kBadPathx;
    }
    // Every record needs at least two one-byte varints.
    if (*count > reader.remaining() / 2) {
        return FormatError::kTooLarge;
    }

    Pathx pathx;
    for (uint64_t index = 0; index < *count; ++index) {
        const std::optional<uint64_t> entry_index = reader.varint();
        const std::optional<uint64_t> path_len = reader.varint();
        if (!entry_index || !path_len) {
            return FormatError::kBadPathx;
        }
        const std::optional<std::span<const std::byte>> path = reader.bytes(static_cast<std::size_t>(*path_len));
        if (!path) {
            return FormatError::kBadPathx;
        }
        if (*entry_index >= entry_count) {
            continue;  // record refers to a missing entry: ignore
        }
        pathx.entries.push_back(PathxEntry{*entry_index, Bytes(path->begin(), path->end())});
    }
    if (reader.remaining() != 0) {
        return FormatError::kBadPathx;
    }
    return pathx;
}

// ---------------------------------------------------------------------------
// META
// ---------------------------------------------------------------------------

std::vector<std::byte> encode_meta(const MetaInfo& meta) {
    std::size_t count = meta.unknown.size();
    count += meta.creator_name ? 1 : 0;
    count += meta.creator_version ? 1 : 0;
    count += meta.created_ns ? 1 : 0;
    count += meta.os ? 1 : 0;
    count += meta.comment ? 1 : 0;
    count += meta.source_root ? 1 : 0;
    count += meta.compression_mode ? 1 : 0;

    BufferWriter writer;
    writer.varint(count);

    const auto put_raw = [&](uint64_t key, const std::optional<Bytes>& value) {
        if (!value) {
            return;
        }
        writer.varint(key);
        writer.varint(value->size());
        writer.bytes(*value);
    };
    put_raw(kMetaCreatorName, meta.creator_name);
    put_raw(kMetaCreatorVersion, meta.creator_version);
    if (meta.created_ns) {
        BufferWriter value;
        value.zigzag(*meta.created_ns);
        writer.varint(kMetaCreatedNs);
        writer.varint(value.size());
        writer.bytes(value.data());
    }
    if (meta.os) {
        writer.varint(kMetaOs);
        writer.varint(1);
        writer.u8(*meta.os);
    }
    put_raw(kMetaComment, meta.comment);
    if (meta.source_root) {
        BufferWriter value;
        value.u8(meta.source_root->encoding);
        value.bytes(meta.source_root->bytes);
        writer.varint(kMetaSourceRoot);
        writer.varint(value.size());
        writer.bytes(value.data());
    }
    put_raw(kMetaCompressionMode, meta.compression_mode);

    for (const MetaField& field : meta.unknown) {
        writer.varint(field.key);
        writer.varint(field.value.size());
        writer.bytes(field.value);
    }
    return writer.take();
}

Result<MetaInfo> decode_meta(std::span<const std::byte> payload) noexcept {
    BufferReader reader(payload);
    const std::optional<uint64_t> count = reader.varint();
    if (!count) {
        return FormatError::kBadMeta;
    }
    if (*count > reader.remaining() / 2) {
        return FormatError::kTooLarge;
    }

    MetaInfo meta;
    bool have_creator_name = false;
    bool have_creator_version = false;
    bool have_created = false;
    bool have_os = false;
    bool have_comment = false;
    bool have_source_root = false;
    bool have_compression = false;

    for (uint64_t index = 0; index < *count; ++index) {
        const std::optional<uint64_t> key = reader.varint();
        const std::optional<uint64_t> len = reader.varint();
        if (!key || !len) {
            return FormatError::kBadMeta;
        }
        const std::optional<std::span<const std::byte>> value = reader.bytes(static_cast<std::size_t>(*len));
        if (!value) {
            return FormatError::kBadMeta;
        }

        const auto take_bytes = [&](std::optional<Bytes>& slot, bool& seen) {
            if (seen) {
                return false;
            }
            seen = true;
            slot = Bytes(value->begin(), value->end());
            return true;
        };

        switch (*key) {
            case kMetaCreatorName:
                if (!take_bytes(meta.creator_name, have_creator_name)) {
                    return FormatError::kBadMeta;
                }
                break;
            case kMetaCreatorVersion:
                if (!take_bytes(meta.creator_version, have_creator_version)) {
                    return FormatError::kBadMeta;
                }
                break;
            case kMetaCreatedNs: {
                if (have_created) {
                    return FormatError::kBadMeta;
                }
                BufferReader value_reader(*value);
                const std::optional<int64_t> created = value_reader.zigzag();
                if (!created || value_reader.remaining() != 0) {
                    return FormatError::kBadMeta;
                }
                meta.created_ns = *created;
                have_created = true;
                break;
            }
            case kMetaOs: {
                if (have_os) {
                    return FormatError::kBadMeta;
                }
                BufferReader value_reader(*value);
                uint8_t os = 0;
                if (!value_reader.u8(os) || value_reader.remaining() != 0) {
                    return FormatError::kBadMeta;
                }
                meta.os = os;
                have_os = true;
                break;
            }
            case kMetaComment:
                if (!take_bytes(meta.comment, have_comment)) {
                    return FormatError::kBadMeta;
                }
                break;
            case kMetaSourceRoot: {
                if (have_source_root) {
                    return FormatError::kBadMeta;
                }
                BufferReader value_reader(*value);
                SourceRoot root;
                if (!value_reader.u8(root.encoding)) {
                    return FormatError::kBadMeta;
                }
                const std::span<const std::byte> rest = value_reader.rest();
                root.bytes.assign(rest.begin(), rest.end());
                meta.source_root = std::move(root);
                have_source_root = true;
                break;
            }
            case kMetaCompressionMode:
                if (!take_bytes(meta.compression_mode, have_compression)) {
                    return FormatError::kBadMeta;
                }
                break;
            default:
                meta.unknown.push_back(MetaField{*key, Bytes(value->begin(), value->end())});
                break;
        }
    }
    if (reader.remaining() != 0) {
        return FormatError::kBadMeta;
    }
    return meta;
}

}  // namespace digamma::format
