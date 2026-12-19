#include "digamma/format/toc.hpp"

#include <set>
#include <string>
#include <utility>

#include "digamma/format/serialize.hpp"

namespace digamma::format {
namespace {

using Bytes = std::vector<std::byte>;

bool is_dot_name(std::span<const std::byte> name) {
    return name.size() == 1 && name[0] == std::byte{'.'};
}

bool is_dotdot_name(std::span<const std::byte> name) {
    return name.size() == 2 && name[0] == std::byte{'.'} && name[1] == std::byte{'.'};
}

FormatError validate_name(std::span<const std::byte> name) {
    if (name.empty() || name.size() > kMaxNameSegment) {
        return FormatError::kBadName;
    }
    for (const std::byte byte : name) {
        if (byte == std::byte{0} || byte == std::byte{'/'}) {
            return FormatError::kBadName;
        }
    }
    if (is_dot_name(name) || is_dotdot_name(name)) {
        return FormatError::kBadName;
    }
    return FormatError::kOk;
}

// Sums run lengths and checks that runs are ordered: block indices never
// decrease and runs inside one block move forward without overlapping.
FormatError extents_total(const std::vector<Extent>& extents, uint64_t& total) {
    uint64_t sum = 0;
    uint64_t last_block = 0;
    uint64_t last_end = 0;
    bool have_last = false;
    for (const Extent& extent : extents) {
        if (extent.length == 0) {
            return FormatError::kBadExtents;
        }
        if (extent.length > UINT64_MAX - sum || extent.offset_in_block > UINT64_MAX - extent.length) {
            return FormatError::kBadExtents;
        }
        if (have_last) {
            if (extent.block < last_block) {
                return FormatError::kBadExtents;
            }
            if (extent.block == last_block && extent.offset_in_block < last_end) {
                return FormatError::kBadExtents;
            }
        }
        sum += extent.length;
        last_block = extent.block;
        last_end = extent.offset_in_block + extent.length;
        have_last = true;
    }
    total = sum;
    return FormatError::kOk;
}

// Checks a fully built entry against the per-entry rules that do not need the
// surrounding entry list.
FormatError validate_entry_local(const TocEntry& entry) {
    if (entry.name.empty()) {
        return FormatError::kMissingProperty;  // NAME is mandatory
    }
    const FormatError name_error = validate_name(entry.name);
    if (name_error != FormatError::kOk) {
        return name_error;
    }
    if (entry.name_encoding > 1) {
        return FormatError::kBadName;
    }
    if (entry.mode && *entry.mode > 0x0FFF) {
        return FormatError::kBadProperty;
    }
    if (entry.type == EntryType::kFile) {
        if (!entry.size || !entry.extents) {
            return FormatError::kMissingProperty;
        }
        uint64_t total = 0;
        const FormatError error = extents_total(*entry.extents, total);
        if (error != FormatError::kOk) {
            return error;
        }
        if (*entry.size != total) {
            return FormatError::kBadExtents;
        }
    }
    if (entry.type == EntryType::kHardlink) {
        if (!entry.link_group) {
            return FormatError::kMissingProperty;
        }
    } else if (entry.link_group) {
        return FormatError::kBadProperty;
    }
    return FormatError::kOk;
}

// ---------------------------------------------------------------------------
// Encoding
// ---------------------------------------------------------------------------

void put_property(BufferWriter& entry, uint64_t pid, const BufferWriter& value) {
    entry.varint(pid);
    entry.varint(value.size());
    entry.bytes(value.data());
}

void encode_extents(BufferWriter& out, const std::vector<Extent>& extents) {
    out.varint(extents.size());
    uint64_t previous_block = 0;
    for (const Extent& extent : extents) {
        out.varint(extent.block - previous_block);
        out.varint(extent.offset_in_block);
        out.varint(extent.length);
        previous_block = extent.block;
    }
}

void encode_entry(BufferWriter& toc_out, const TocEntry& entry) {
    BufferWriter tlvs;

    {
        BufferWriter value;
        value.u8(static_cast<uint8_t>(entry.type));
        put_property(tlvs, kPropType, value);
    }
    {
        BufferWriter value;
        value.u8(entry.name_encoding);
        value.bytes(entry.name);
        put_property(tlvs, kPropName, value);
    }
    if (entry.parent) {
        BufferWriter value;
        value.varint(*entry.parent);
        put_property(tlvs, kPropParent, value);
    }
    const auto put_zigzag = [&](uint64_t pid, const std::optional<int64_t>& field) {
        if (!field) {
            return;
        }
        BufferWriter value;
        value.zigzag(*field);
        put_property(tlvs, pid, value);
    };
    put_zigzag(kPropMtime, entry.mtime);
    put_zigzag(kPropCtime, entry.ctime);
    put_zigzag(kPropAtime, entry.atime);
    if (entry.mode) {
        BufferWriter value;
        value.varint(*entry.mode);
        put_property(tlvs, kPropMode, value);
    }
    if (entry.dos_attr) {
        BufferWriter value;
        value.varint(*entry.dos_attr);
        put_property(tlvs, kPropDosAttr, value);
    }
    if (entry.size) {
        BufferWriter value;
        value.varint(*entry.size);
        put_property(tlvs, kPropSize, value);
    }
    if (entry.extents) {
        BufferWriter value;
        encode_extents(value, *entry.extents);
        put_property(tlvs, kPropExtents, value);
    }
    if (entry.file_hash) {
        BufferWriter value;
        value.u8(entry.file_hash->algorithm);
        value.bytes(entry.file_hash->digest);
        put_property(tlvs, kPropFileHash, value);
    }
    if (entry.symlink_target) {
        BufferWriter value;
        value.u8(entry.symlink_target->flags);
        value.bytes(entry.symlink_target->target);
        put_property(tlvs, kPropSymlinkTarget, value);
    }
    if (entry.link_group) {
        BufferWriter value;
        value.varint(*entry.link_group);
        put_property(tlvs, kPropLinkGroup, value);
    }
    if (entry.extra) {
        BufferWriter value;
        for (const ExtraField& field : *entry.extra) {
            value.varint(field.pid);
            value.varint(field.value.size());
            value.bytes(field.value);
        }
        put_property(tlvs, kPropExtra, value);
    }
    if (entry.unsafe_path) {
        BufferWriter value;
        put_property(tlvs, kPropUnsafePath, value);
    }

    toc_out.varint(tlvs.size());
    toc_out.bytes(tlvs.data());
}

// ---------------------------------------------------------------------------
// Decoding
// ---------------------------------------------------------------------------

FormatError decode_extents(BufferReader& reader, std::vector<Extent>& out) {
    const std::optional<uint64_t> count = reader.varint();
    if (!count) {
        return FormatError::kBadExtents;
    }
    // Each run needs at least three one-byte varints.
    if (*count > reader.remaining() / 3) {
        return FormatError::kBadExtents;
    }
    out.reserve(static_cast<std::size_t>(*count));

    uint64_t previous_block = 0;
    uint64_t last_block = 0;
    uint64_t last_end = 0;
    bool have_last = false;
    for (uint64_t index = 0; index < *count; ++index) {
        const std::optional<uint64_t> delta = reader.varint();
        const std::optional<uint64_t> offset = reader.varint();
        const std::optional<uint64_t> length = reader.varint();
        if (!delta || !offset || !length) {
            return FormatError::kBadExtents;
        }
        if (*length == 0) {
            return FormatError::kBadExtents;
        }
        if (*delta > UINT64_MAX - previous_block) {
            return FormatError::kBadExtents;
        }
        const uint64_t block = previous_block + *delta;
        if (*offset > UINT64_MAX - *length) {
            return FormatError::kBadExtents;
        }
        if (have_last) {
            if (block < last_block) {
                return FormatError::kBadExtents;
            }
            if (block == last_block && *offset < last_end) {
                return FormatError::kBadExtents;  // overlap or backwards inside a block
            }
        }
        previous_block = block;
        last_block = block;
        last_end = *offset + *length;
        have_last = true;
        out.push_back(Extent{block, *offset, *length});
    }
    return FormatError::kOk;
}

FormatError parse_entry_tlv(std::span<const std::byte> bytes, TocEntry& entry, bool& have_type, bool& have_name) {
    BufferReader reader(bytes);
    have_type = false;
    have_name = false;

    while (reader.remaining() > 0) {
        const std::optional<uint64_t> pid = reader.varint();
        const std::optional<uint64_t> size = reader.varint();
        if (!pid || !size) {
            return FormatError::kBadEntry;
        }
        const std::optional<std::span<const std::byte>> value = reader.bytes(static_cast<std::size_t>(*size));
        if (!value) {
            return FormatError::kBadEntry;
        }

        switch (*pid) {
            case kPropType: {
                if (have_type) {
                    return FormatError::kDuplicateProperty;
                }
                BufferReader value_reader(*value);
                uint8_t raw = 0;
                if (!value_reader.u8(raw) || raw > static_cast<uint8_t>(EntryType::kOther)) {
                    return FormatError::kBadProperty;
                }
                entry.type = static_cast<EntryType>(raw);
                have_type = true;
                break;
            }
            case kPropName: {
                if (have_name) {
                    return FormatError::kDuplicateProperty;
                }
                BufferReader value_reader(*value);
                uint8_t encoding = 0;
                if (!value_reader.u8(encoding)) {
                    return FormatError::kBadProperty;
                }
                if (encoding > 1) {
                    return FormatError::kBadName;
                }
                const std::span<const std::byte> name = value_reader.rest();
                const FormatError name_error = validate_name(name);
                if (name_error != FormatError::kOk) {
                    return name_error;
                }
                entry.name_encoding = encoding;
                entry.name.assign(name.begin(), name.end());
                have_name = true;
                break;
            }
            case kPropParent: {
                if (entry.parent) {
                    return FormatError::kDuplicateProperty;
                }
                BufferReader value_reader(*value);
                const std::optional<uint64_t> parent = value_reader.varint();
                if (!parent) {
                    return FormatError::kBadProperty;
                }
                entry.parent = *parent;
                break;
            }
            case kPropMtime:
            case kPropCtime:
            case kPropAtime: {
                std::optional<int64_t>* slot = *pid == kPropMtime ? &entry.mtime
                                            : *pid == kPropCtime ? &entry.ctime
                                                                 : &entry.atime;
                if (*slot) {
                    return FormatError::kDuplicateProperty;
                }
                BufferReader value_reader(*value);
                const std::optional<int64_t> decoded = value_reader.zigzag();
                if (!decoded) {
                    return FormatError::kBadProperty;
                }
                *slot = *decoded;
                break;
            }
            case kPropMode: {
                if (entry.mode) {
                    return FormatError::kDuplicateProperty;
                }
                BufferReader value_reader(*value);
                const std::optional<uint64_t> mode = value_reader.varint();
                if (!mode || *mode > 0x0FFF) {
                    return FormatError::kBadProperty;
                }
                entry.mode = static_cast<uint32_t>(*mode);
                break;
            }
            case kPropDosAttr: {
                if (entry.dos_attr) {
                    return FormatError::kDuplicateProperty;
                }
                BufferReader value_reader(*value);
                const std::optional<uint64_t> attr = value_reader.varint();
                if (!attr || *attr > 0xFFFF'FFFFull) {
                    return FormatError::kBadProperty;
                }
                entry.dos_attr = static_cast<uint32_t>(*attr);
                break;
            }
            case kPropSize: {
                if (entry.size) {
                    return FormatError::kDuplicateProperty;
                }
                BufferReader value_reader(*value);
                const std::optional<uint64_t> size_value = value_reader.varint();
                if (!size_value) {
                    return FormatError::kBadProperty;
                }
                entry.size = *size_value;
                break;
            }
            case kPropExtents: {
                if (entry.extents) {
                    return FormatError::kDuplicateProperty;
                }
                BufferReader value_reader(*value);
                std::vector<Extent> extents;
                const FormatError error = decode_extents(value_reader, extents);
                if (error != FormatError::kOk) {
                    return error;
                }
                entry.extents = std::move(extents);
                break;
            }
            case kPropFileHash: {
                if (entry.file_hash) {
                    return FormatError::kDuplicateProperty;
                }
                BufferReader value_reader(*value);
                FileHash hash;
                if (!value_reader.u8(hash.algorithm)) {
                    return FormatError::kBadProperty;
                }
                const std::optional<std::span<const std::byte>> digest = value_reader.bytes(32);
                if (!digest || value_reader.remaining() != 0) {
                    return FormatError::kBadProperty;
                }
                for (std::size_t index = 0; index < 32; ++index) {
                    hash.digest[index] = (*digest)[index];
                }
                entry.file_hash = hash;
                break;
            }
            case kPropSymlinkTarget: {
                if (entry.symlink_target) {
                    return FormatError::kDuplicateProperty;
                }
                BufferReader value_reader(*value);
                SymlinkTarget target;
                if (!value_reader.u8(target.flags)) {
                    return FormatError::kBadProperty;
                }
                const std::span<const std::byte> rest = value_reader.rest();
                if (rest.size() > kMaxNameSegment) {
                    return FormatError::kTooLarge;
                }
                for (const std::byte byte : rest) {
                    if (byte == std::byte{0}) {
                        return FormatError::kBadProperty;
                    }
                }
                target.target.assign(rest.begin(), rest.end());
                entry.symlink_target = std::move(target);
                break;
            }
            case kPropLinkGroup: {
                if (entry.link_group) {
                    return FormatError::kDuplicateProperty;
                }
                BufferReader value_reader(*value);
                const std::optional<uint64_t> group = value_reader.varint();
                if (!group) {
                    return FormatError::kBadProperty;
                }
                entry.link_group = *group;
                break;
            }
            case kPropExtra: {
                if (entry.extra) {
                    return FormatError::kDuplicateProperty;
                }
                BufferReader value_reader(*value);
                std::vector<ExtraField> fields;
                while (value_reader.remaining() > 0) {
                    const std::optional<uint64_t> extra_pid = value_reader.varint();
                    const std::optional<uint64_t> extra_size = value_reader.varint();
                    if (!extra_pid || !extra_size) {
                        return FormatError::kBadExtra;
                    }
                    const std::optional<std::span<const std::byte>> extra_value =
                        value_reader.bytes(static_cast<std::size_t>(*extra_size));
                    if (!extra_value) {
                        return FormatError::kBadExtra;
                    }
                    fields.push_back(ExtraField{*extra_pid, Bytes(extra_value->begin(), extra_value->end())});
                }
                entry.extra = std::move(fields);
                break;
            }
            case kPropUnsafePath: {
                if (!value->empty()) {
                    return FormatError::kBadProperty;
                }
                entry.unsafe_path = true;
                break;
            }
            default:
                if (*pid >= kPidRequiredThreshold) {
                    return FormatError::kBadEntry;  // unknown required property
                }
                break;  // unknown optional: skip
        }
    }
    return FormatError::kOk;
}

}  // namespace

Result<std::vector<std::byte>> encode_toc(const Toc& toc) {
    for (const CodecInfo& codec : toc.codecs) {
        if (codec.name.size() > kMaxNameSegment || codec.params.size() > kMaxNameSegment) {
            return FormatError::kTooLarge;
        }
    }
    for (const TocEntry& entry : toc.entries) {
        const FormatError error = validate_entry_local(entry);
        if (error != FormatError::kOk) {
            return error;
        }
    }

    BufferWriter writer;
    writer.varint(toc.entries.size());
    writer.varint(toc.codecs.size());
    writer.i64(toc.time_base);

    uint64_t flags = toc.toc_flags;
    if (toc.codecs.empty()) {
        flags &= ~kTocfCodecTable;
    } else {
        flags |= kTocfCodecTable;
    }
    writer.varint(flags);

    for (const CodecInfo& codec : toc.codecs) {
        writer.u16(codec.codec_id);
        writer.varint(codec.name.size());
        writer.bytes(codec.name);
        writer.varint(codec.params.size());
        writer.bytes(codec.params);
    }
    for (const TocEntry& entry : toc.entries) {
        encode_entry(writer, entry);
    }
    return writer.take();
}

Result<Toc> decode_toc(std::span<const std::byte> payload) noexcept {
    BufferReader reader(payload);
    Toc toc;

    const std::optional<uint64_t> entry_count = reader.varint();
    const std::optional<uint64_t> codec_count = reader.varint();
    if (!entry_count || !codec_count) {
        return FormatError::kBadToc;
    }
    if (!reader.i64(toc.time_base)) {
        return FormatError::kBadToc;
    }
    const std::optional<uint64_t> flags = reader.varint();
    if (!flags) {
        return FormatError::kBadToc;
    }
    toc.toc_flags = *flags;
    if ((toc.toc_flags & kTocfRequiredUnknownMask) != 0) {
        return FormatError::kBadToc;  // unknown required bit
    }
    const bool codec_bit = (toc.toc_flags & kTocfCodecTable) != 0;
    if (codec_bit != (*codec_count > 0)) {
        return FormatError::kBadToc;
    }

    // Each codec entry is at least 4 bytes; each TOC entry at least 1.
    if (*codec_count > reader.remaining() / 4) {
        return FormatError::kTooLarge;
    }
    toc.codecs.reserve(static_cast<std::size_t>(*codec_count));
    std::set<uint16_t> codec_ids;
    for (uint64_t index = 0; index < *codec_count; ++index) {
        CodecInfo codec;
        if (!reader.u16(codec.codec_id)) {
            return FormatError::kBadToc;
        }
        const std::optional<uint64_t> name_len = reader.varint();
        if (!name_len || *name_len > kMaxNameSegment) {
            return FormatError::kTooLarge;
        }
        const std::optional<std::span<const std::byte>> name = reader.bytes(static_cast<std::size_t>(*name_len));
        if (!name) {
            return FormatError::kBadToc;
        }
        codec.name.assign(name->begin(), name->end());
        const std::optional<uint64_t> params_len = reader.varint();
        if (!params_len || *params_len > kMaxNameSegment) {
            return FormatError::kTooLarge;
        }
        const std::optional<std::span<const std::byte>> params =
            reader.bytes(static_cast<std::size_t>(*params_len));
        if (!params) {
            return FormatError::kBadToc;
        }
        codec.params.assign(params->begin(), params->end());
        if (!codec_ids.insert(codec.codec_id).second) {
            return FormatError::kBadToc;  // duplicate codec id
        }
        toc.codecs.push_back(std::move(codec));
    }

    if (*entry_count > reader.remaining()) {
        return FormatError::kTooLarge;
    }
    toc.entries.reserve(static_cast<std::size_t>(*entry_count));

    std::set<std::pair<uint64_t, std::string>> names;
    std::vector<uint64_t> dir_stack;
    for (uint64_t index = 0; index < *entry_count; ++index) {
        const std::optional<uint64_t> entry_len = reader.varint();
        if (!entry_len) {
            return FormatError::kBadEntry;
        }
        const std::optional<std::span<const std::byte>> entry_bytes =
            reader.bytes(static_cast<std::size_t>(*entry_len));
        if (!entry_bytes) {
            return FormatError::kBadEntry;  // entry_len runs past the payload
        }

        TocEntry entry;
        bool have_type = false;
        bool have_name = false;
        const FormatError parse_error = parse_entry_tlv(*entry_bytes, entry, have_type, have_name);
        if (parse_error != FormatError::kOk) {
            return parse_error;
        }
        if (!have_type || !have_name) {
            return FormatError::kMissingProperty;
        }

        // Entry-local consistency.
        const FormatError local_error = validate_entry_local(entry);
        if (local_error != FormatError::kOk) {
            return local_error;
        }

        // Cross-entry rules.
        if (entry.parent) {
            if (*entry.parent >= index) {
                return FormatError::kBadParent;
            }
            if (toc.entries[*entry.parent].type != EntryType::kDir) {
                return FormatError::kBadParent;
            }
        }
        if (entry.link_group) {
            if (*entry.link_group >= index || toc.entries[*entry.link_group].type != EntryType::kFile) {
                return FormatError::kBadProperty;
            }
        }

        const uint64_t parent_key = entry.parent ? *entry.parent : UINT64_MAX;
        const std::string name_key(reinterpret_cast<const char*>(entry.name.data()), entry.name.size());
        if (!names.insert({parent_key, name_key}).second) {
            return FormatError::kDuplicateEntry;
        }

        // Pre-order: parent must be on the current path and subtrees contiguous.
        if (!entry.parent) {
            dir_stack.clear();
        } else {
            while (!dir_stack.empty() && dir_stack.back() != *entry.parent) {
                dir_stack.pop_back();
            }
            if (dir_stack.empty()) {
                return FormatError::kBadEntry;
            }
        }
        if (entry.type == EntryType::kDir) {
            dir_stack.push_back(index);
        }

        toc.entries.push_back(std::move(entry));
    }

    if (reader.remaining() != 0) {
        return FormatError::kBadToc;  // trailing bytes after the entries
    }
    return toc;
}

FormatError validate_toc_against_blocks(const Toc& toc,
                                        std::span<const uint64_t> block_uncompressed_sizes) noexcept {
    for (const TocEntry& entry : toc.entries) {
        if (!entry.extents) {
            continue;
        }
        for (const Extent& extent : *entry.extents) {
            if (extent.block >= block_uncompressed_sizes.size()) {
                return FormatError::kBadExtents;
            }
            const uint64_t block_size = block_uncompressed_sizes[static_cast<std::size_t>(extent.block)];
            if (extent.offset_in_block > block_size || extent.length > block_size - extent.offset_in_block) {
                return FormatError::kBadExtents;
            }
        }
    }
    return FormatError::kOk;
}

}  // namespace digamma::format
