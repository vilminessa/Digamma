#include "payload.hpp"

#include <algorithm>
#include <limits>
#include <new>
#include <stdexcept>
#include <utility>

#include "digamma/codec/dglz2/dglz2.hpp"
#include "digamma/codec/dglz2/params.hpp"
#include "../dglz2/compress_internal.hpp"
#include "png_segment.hpp"

namespace digamma::codec::media {
namespace {

using detail::EntryInput;
using detail::EntryRecord;
using detail::PayloadLayout;
using detail::StreamInput;
using detail::StreamRecord;

// v1 defines no payload-wide flag bits: every bit is reserved for a later
// version and a set bit means the reader does not know a required feature.
constexpr std::uint8_t kNoPayloadFlags = 0;

constexpr std::size_t kMaxVarintBytes = 10;
constexpr dglz2::MatchFinderParams kStagedMaxMatchFinderParams{64, 96, 2};

// Conservative lower bound on one entry in the envelope: one byte each for
// original_size, recipe_id, stream_count, raw_size and comp_size. It only
// bounds entry_count against the payload before allocating; the real minimum
// of a recipe 0 record is 6 bytes (the 1-byte recipe header is counted too),
// so the bound is safe but loose. Not a format constant.
constexpr std::size_t kMinEntryBytes = 5;

// Canonical LEB128 for u64 (docs/FORMAT.md §1): at most 10 bytes, no overflow,
// no overlong encoding.
[[nodiscard]] Status read_varint(std::span<const std::byte> data, std::size_t& cursor,
                                 std::uint64_t& value) noexcept {
    std::uint64_t result = 0;
    for (std::size_t index = 0; index < kMaxVarintBytes; ++index) {
        if (index >= data.size() - cursor) {
            return Status::kTruncated;
        }
        const std::uint8_t byte = std::to_integer<std::uint8_t>(data[cursor + index]);
        if (index == kMaxVarintBytes - 1) {
            if ((byte & 0x80u) != 0) {
                return Status::kInvalid;  // would need an 11th byte
            }
            if ((byte & 0x7Eu) != 0) {
                return Status::kInvalid;  // bits above bit 63
            }
        }
        result |= static_cast<std::uint64_t>(byte & 0x7Fu) << (7 * index);
        if ((byte & 0x80u) == 0) {
            if (index > 0 && byte == 0) {
                return Status::kInvalid;  // redundant trailing zero: non-canonical
            }
            cursor += index + 1;
            value = result;
            return Status::kOk;
        }
    }
    return Status::kInvalid;
}

void append_varint(std::vector<std::byte>& out, std::uint64_t value) {
    while (value >= 0x80) {
        out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>((value & 0x7Fu) | 0x80u)));
        value >>= 7;
    }
    out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(value)));
}

}  // namespace

namespace detail {

Status parse_layout(std::span<const std::byte> payload, std::uint32_t max_block_size,
                    PayloadLayout& out) noexcept {
    if (max_block_size == 0) {
        return Status::kInvalid;
    }
    PayloadLayout layout;
    if (payload.size() < 2) {
        return Status::kTruncated;
    }
    layout.version = std::to_integer<std::uint8_t>(payload[0]);
    if (layout.version != kPayloadVersion) {
        return Status::kUnsupported;
    }
    layout.flags = std::to_integer<std::uint8_t>(payload[1]);
    if (layout.flags != kNoPayloadFlags) {
        return Status::kUnsupported;
    }

    std::size_t cursor = 2;
    std::uint64_t entry_count = 0;
    Status status = read_varint(payload, cursor, entry_count);
    if (failed(status)) {
        return status;
    }
    if (entry_count == 0 || entry_count > kMaxEntries) {
        return Status::kInvalid;
    }
    // No allocation before the count is validated against the bytes that are
    // actually there: a corrupt count must not reserve gigabytes.
    if (entry_count > (payload.size() - cursor) / kMinEntryBytes) {
        return Status::kTruncated;
    }
    try {
        layout.entries.resize(static_cast<std::size_t>(entry_count));
    } catch (const std::bad_alloc&) {
        return Status::kOutOfMemory;
    }

    std::uint64_t total_original = 0;
    std::uint64_t total_comp = 0;
    for (EntryRecord& entry : layout.entries) {
        status = read_varint(payload, cursor, entry.original_size);
        if (failed(status)) {
            return status;
        }
        if (entry.original_size > max_block_size) {
            return Status::kInvalid;
        }
        total_original += entry.original_size;
        if (total_original > max_block_size) {
            return Status::kInvalid;
        }

        if (cursor >= payload.size()) {
            return Status::kTruncated;
        }
        entry.recipe_id = std::to_integer<std::uint8_t>(payload[cursor++]);
        if (entry.recipe_id != kRecipeDglz2) {
            return Status::kUnsupported;
        }
        // Recipe 0 header: one stream_flags byte.
        if (cursor >= payload.size()) {
            return Status::kTruncated;
        }
        entry.stream_flags = std::to_integer<std::uint8_t>(payload[cursor++]);
        if ((entry.stream_flags & static_cast<std::uint8_t>(~kKnownStreamFlags)) != 0) {
            return Status::kUnsupported;
        }

        if (cursor >= payload.size()) {
            return Status::kTruncated;
        }
        entry.stream_count = std::to_integer<std::uint8_t>(payload[cursor++]);
        // Bound the count before indexing the fixed stream array; recipe 0
        // narrows it to exactly one stream.
        if (entry.stream_count == 0 || entry.stream_count > kMaxStreamsPerEntry) {
            return Status::kInvalid;
        }
        if (entry.stream_count != kRecipeDglz2StreamCount) {
            return Status::kInvalid;
        }

        std::uint64_t entry_raw = 0;
        for (std::uint8_t index = 0; index < entry.stream_count; ++index) {
            StreamRecord& stream = entry.streams[index];
            status = read_varint(payload, cursor, stream.raw_size);
            if (failed(status)) {
                return status;
            }
            status = read_varint(payload, cursor, stream.comp_size);
            if (failed(status)) {
                return status;
            }
            if ((stream.raw_size == 0) != (stream.comp_size == 0)) {
                return Status::kInvalid;  // an empty stream has nothing to decode
            }
            if (stream.raw_size > entry.original_size) {
                return Status::kInvalid;
            }
            entry_raw += stream.raw_size;
            if (entry_raw > entry.original_size) {
                return Status::kInvalid;
            }
            // A crafted comp_size can wrap the running sum and slip past the
            // conservative check below, so the add is overflow-checked first.
            if (stream.comp_size > std::numeric_limits<std::uint64_t>::max() - total_comp) {
                return Status::kTruncated;
            }
            total_comp += stream.comp_size;
            // Conservative while the table is still being read (it counts the
            // unread records too); the exact check is below.
            if (total_comp > payload.size() - cursor) {
                return Status::kTruncated;
            }
        }
        if (entry_raw != entry.original_size) {
            return Status::kCorrupt;
        }
    }

    layout.data_offset = cursor;
    const std::size_t remaining = payload.size() - cursor;
    if (total_comp > remaining) {
        return Status::kTruncated;
    }
    if (total_comp < remaining) {
        return Status::kCorrupt;  // trailing bytes are not padding
    }
    layout.data_size = static_cast<std::size_t>(total_comp);
    out = std::move(layout);
    return Status::kOk;
}

Status parse_layout_v2(std::span<const std::byte> payload, std::uint32_t max_block_size,
                       PayloadLayoutV2& out) noexcept {
    if (max_block_size == 0) {
        return Status::kInvalid;
    }
    PayloadLayoutV2 layout;
    if (payload.size() < 2) {
        return Status::kTruncated;
    }
    layout.version = std::to_integer<std::uint8_t>(payload[0]);
    if (layout.version != kPayloadVersion2) {
        return Status::kUnsupported;
    }
    layout.flags = std::to_integer<std::uint8_t>(payload[1]);
    if (layout.flags != 0) {
        return Status::kUnsupported;
    }

    std::size_t cursor = 2;
    std::uint64_t entry_count = 0;
    Status status = read_varint(payload, cursor, entry_count);
    if (failed(status)) {
        return status;
    }
    if (entry_count == 0 || entry_count > kMaxEntries) {
        return Status::kInvalid;
    }
    constexpr std::size_t kMinV2EntryBytes = 7;
    if (entry_count > (payload.size() - cursor) / kMinV2EntryBytes) {
        return Status::kTruncated;
    }
    try {
        layout.entries.resize(static_cast<std::size_t>(entry_count));
    } catch (const std::bad_alloc&) {
        return Status::kOutOfMemory;
    }

    std::uint64_t total_original = 0;
    std::uint64_t total_comp = 0;
    for (EntryRecordV2& entry : layout.entries) {
        status = read_varint(payload, cursor, entry.original_size);
        if (failed(status)) {
            return status;
        }
        if (entry.original_size > max_block_size ||
            entry.original_size > std::numeric_limits<std::uint64_t>::max() - total_original) {
            return Status::kInvalid;
        }
        total_original += entry.original_size;
        if (total_original > max_block_size) {
            return Status::kInvalid;
        }
        if (cursor >= payload.size()) {
            return Status::kTruncated;
        }
        entry.recipe_id = std::to_integer<std::uint8_t>(payload[cursor++]);
        if (entry.recipe_id != kRecipeDglz2 &&
            entry.recipe_id != kRecipePngStoredDeflate) {
            return Status::kUnsupported;
        }

        std::uint64_t header_size = 0;
        status = read_varint(payload, cursor, header_size);
        if (failed(status)) {
            return status;
        }
        if (header_size > kMaxV2HeaderSize) {
            return Status::kInvalid;
        }
        if (header_size > payload.size() - cursor) {
            return Status::kTruncated;
        }
        if ((entry.recipe_id == kRecipeDglz2 && header_size != 0) ||
            (entry.recipe_id == kRecipePngStoredDeflate && header_size == 0)) {
            return Status::kInvalid;
        }
        try {
            entry.recipe_header.assign(payload.begin() + static_cast<std::ptrdiff_t>(cursor),
                                       payload.begin() + static_cast<std::ptrdiff_t>(
                                                             cursor + header_size));
        } catch (const std::bad_alloc&) {
            return Status::kOutOfMemory;
        }
        cursor += static_cast<std::size_t>(header_size);

        if (cursor >= payload.size()) {
            return Status::kTruncated;
        }
        entry.stream_flags = std::to_integer<std::uint8_t>(payload[cursor++]);
        if ((entry.stream_flags & static_cast<std::uint8_t>(~kKnownStreamFlags)) != 0) {
            return Status::kUnsupported;
        }
        if (cursor >= payload.size()) {
            return Status::kTruncated;
        }
        entry.stream_count = std::to_integer<std::uint8_t>(payload[cursor++]);
        if (entry.stream_count == 0 || entry.stream_count > kMaxStreamsPerEntry) {
            return Status::kInvalid;
        }
        if (entry.stream_count != 1) {
            return Status::kInvalid;
        }

        std::uint64_t entry_raw = 0;
        for (std::uint8_t index = 0; index < entry.stream_count; ++index) {
            StreamRecord& stream = entry.streams[index];
            status = read_varint(payload, cursor, stream.raw_size);
            if (failed(status)) {
                return status;
            }
            status = read_varint(payload, cursor, stream.comp_size);
            if (failed(status)) {
                return status;
            }
            if ((stream.raw_size == 0) != (stream.comp_size == 0)) {
                return Status::kInvalid;
            }
            if (stream.raw_size > entry.original_size ||
                stream.raw_size > std::numeric_limits<std::uint64_t>::max() - entry_raw) {
                return Status::kInvalid;
            }
            entry_raw += stream.raw_size;
            if (entry_raw > entry.original_size) {
                return Status::kInvalid;
            }
            if (stream.comp_size > std::numeric_limits<std::uint64_t>::max() - total_comp) {
                return Status::kTruncated;
            }
            total_comp += stream.comp_size;
            if (total_comp > payload.size() - cursor) {
                return Status::kTruncated;
            }
        }
        if (entry_raw != entry.original_size) {
            return Status::kCorrupt;
        }
        if ((entry.stream_flags & kStreamStored) != 0 &&
            entry.streams[0].comp_size != entry.streams[0].raw_size) {
            return Status::kCorrupt;
        }
    }

    layout.data_offset = cursor;
    const std::size_t remaining = payload.size() - cursor;
    if (total_comp > remaining) {
        return Status::kTruncated;
    }
    if (total_comp < remaining) {
        return Status::kCorrupt;
    }
    layout.data_size = static_cast<std::size_t>(total_comp);
    out = std::move(layout);
    return Status::kOk;
}

Status serialize_payload(std::span<const EntryInput> entries, std::vector<std::byte>& out) noexcept {
    if (entries.empty() || entries.size() > kMaxEntries) {
        return Status::kInvalid;
    }
    try {
        out.clear();
        out.push_back(static_cast<std::byte>(kPayloadVersion));
        out.push_back(std::byte{kNoPayloadFlags});
        append_varint(out, entries.size());
        for (const EntryInput& entry : entries) {
            if (entry.recipe_id != kRecipeDglz2) {
                return Status::kInvalid;  // v1 implements recipe 0 only
            }
            if (entry.streams.empty() || entry.streams.size() > kMaxStreamsPerEntry) {
                return Status::kInvalid;
            }
            append_varint(out, entry.original_size);
            out.push_back(static_cast<std::byte>(entry.recipe_id));
            out.push_back(static_cast<std::byte>(entry.stream_flags));
            out.push_back(static_cast<std::byte>(entry.streams.size()));
            for (const StreamInput& stream : entry.streams) {
                append_varint(out, stream.raw_size);
                append_varint(out, stream.bytes.size());
            }
        }
        for (const EntryInput& entry : entries) {
            for (const StreamInput& stream : entry.streams) {
                out.insert(out.end(), stream.bytes.begin(), stream.bytes.end());
            }
        }
    } catch (const std::bad_alloc&) {
        return Status::kOutOfMemory;
    }
    return Status::kOk;
}

Status serialize_payload_v2(std::span<const EntryInputV2> entries,
                            std::vector<std::byte>& out) noexcept {
    if (entries.empty() || entries.size() > kMaxEntries) {
        return Status::kInvalid;
    }
    try {
        out.clear();
        out.push_back(static_cast<std::byte>(kPayloadVersion2));
        out.push_back(std::byte{0});
        append_varint(out, entries.size());
        std::uint64_t total_original = 0;
        for (const EntryInputV2& entry : entries) {
            if (entry.recipe_id != kRecipeDglz2 &&
                entry.recipe_id != kRecipePngStoredDeflate) {
                return Status::kUnsupported;
            }
            if ((entry.recipe_id == kRecipeDglz2 && !entry.recipe_header.empty()) ||
                (entry.recipe_id == kRecipePngStoredDeflate && entry.recipe_header.empty()) ||
                entry.recipe_header.size() > kMaxV2HeaderSize ||
                (entry.stream_flags & static_cast<std::uint8_t>(~kKnownStreamFlags)) != 0 ||
                entry.streams.size() != 1) {
                return Status::kInvalid;
            }
            if (entry.original_size > std::numeric_limits<std::uint64_t>::max() - total_original) {
                return Status::kInvalid;
            }
            total_original += entry.original_size;
            const StreamInput& stream = entry.streams[0];
            if (stream.raw_size != entry.original_size ||
                ((stream.raw_size == 0) != stream.bytes.empty()) ||
                ((entry.stream_flags & kStreamStored) != 0 &&
                 stream.bytes.size() != stream.raw_size)) {
                return Status::kInvalid;
            }
            append_varint(out, entry.original_size);
            out.push_back(static_cast<std::byte>(entry.recipe_id));
            append_varint(out, entry.recipe_header.size());
            out.insert(out.end(), entry.recipe_header.begin(), entry.recipe_header.end());
            out.push_back(static_cast<std::byte>(entry.stream_flags));
            out.push_back(std::byte{1});
            append_varint(out, stream.raw_size);
            append_varint(out, stream.bytes.size());
        }
        for (const EntryInputV2& entry : entries) {
            out.insert(out.end(), entry.streams[0].bytes.begin(), entry.streams[0].bytes.end());
        }
    } catch (const std::bad_alloc&) {
        return Status::kOutOfMemory;
    } catch (const std::length_error&) {
        return Status::kOutOfMemory;
    }
    return Status::kOk;
}

bool payload_uses_png_schema2(std::span<const std::byte> payload) noexcept try {
    PayloadLayoutV2 layout;
    if (parse_layout_v2(payload, dglz2::kMaxBlockSize, layout) != Status::kOk) {
        return false;
    }
    for (const EntryRecordV2& entry : layout.entries) {
        if (entry.recipe_id == kRecipePngStoredDeflate &&
            entry.recipe_header.size() >= 6 &&
            entry.recipe_header[0] == std::byte{'M'} &&
            entry.recipe_header[1] == std::byte{'2'} &&
            entry.recipe_header[2] == std::byte{'P'} &&
            entry.recipe_header[3] == std::byte{'N'} &&
            entry.recipe_header[4] == std::byte{2} &&
            entry.recipe_header[5] == std::byte{1}) {
            return true;
        }
    }
    return false;
} catch (...) {
    return false;
}

}  // namespace detail

Params params_of(const Config& config) noexcept {
    return Params{dglz2::params_of(config.inner)};
}

Status encode_params(const Params& params, std::vector<std::byte>& out) noexcept {
    return dglz2::encode_params(params.dglz2_params, out);
}

Status decode_params(std::span<const std::byte> data, Params& out) noexcept {
    dglz2::CodecParams parsed;
    const Status status = dglz2::decode_params(data, parsed);
    if (ok(status)) {
        out = Params{parsed};
    }
    return status;
}

Result compress(std::span<const std::byte> data, const Config& config) noexcept {
    try {
        const Status config_status = config.validate();
        if (failed(config_status)) {
            return {config_status, {}};
        }
        if (data.size() > config.max_block_size ||
            data.size() > std::numeric_limits<std::uint32_t>::max()) {
            return {Status::kInvalid, {}};
        }

        // Recipe 0: one stream over the whole entry. The stream is a DGLZ2 payload
        // when that is smaller, the raw bytes otherwise (STORE fallback). Empty
        // input has no DGLZ2 representation, so it is always stored.
        bool stored = true;
        std::vector<std::byte> inner;
        if (!data.empty()) {
            // The wrapper's block limit also bounds the inner DGLZ2 stream: a
            // caller limit below the codec default must not be widened by the
            // nested call.
            dglz2::Config inner_config = config.inner;
            inner_config.max_block_size =
                std::min(config.max_block_size, inner_config.max_block_size);
            dglz2::Result compressed = dglz2::compress(data, inner_config);
            if (compressed.ok()) {
                if (!config.store_fallback || compressed.bytes.size() < data.size()) {
                    stored = false;
                    inner = std::move(compressed.bytes);
                }
            } else if (compressed.status == Status::kUnsupported) {
                stored = true;  // the recipe cannot encode this block; STORE always can
            } else {
                return {compressed.status, {}};
            }
        }

        const std::span<const std::byte> stream_bytes =
            stored ? data : std::span<const std::byte>(inner);
        const detail::StreamInput stream{data.size(), stream_bytes};
        const detail::EntryInput entry{data.size(), kRecipeDglz2,
                                       static_cast<std::uint8_t>(stored ? detail::kStreamStored : 0),
                                       {&stream, 1}};
        Result result;
        result.status = detail::serialize_payload({&entry, 1}, result.bytes);
        if (!result.ok()) {
            result.bytes.clear();
        }
        return result;
    } catch (const std::bad_alloc&) {
        // Includes std::bad_array_new_length.
        return {Status::kOutOfMemory, {}};
    } catch (const std::length_error&) {
        return {Status::kOutOfMemory, {}};
    }
}

namespace detail {
namespace {

[[nodiscard]] Result encode_v2_recipe0(std::span<const std::byte> data,
                                       const Config& config,
                                       const dglz2::MatchFinderParams* match_finder = nullptr) noexcept {
    bool stored = true;
    std::vector<std::byte> inner;
    if (!data.empty()) {
        dglz2::Config inner_config = config.inner;
        inner_config.max_block_size =
            std::min(config.max_block_size, inner_config.max_block_size);
        dglz2::Result compressed =
            match_finder == nullptr
                ? dglz2::compress(data, inner_config)
                : dglz2::detail::compress_with_match_finder(data, inner_config, *match_finder);
        if (compressed.ok()) {
            if (!config.store_fallback || compressed.bytes.size() < data.size()) {
                stored = false;
                inner = std::move(compressed.bytes);
            }
        } else if (compressed.status != Status::kUnsupported) {
            return {compressed.status, {}};
        }
    }
    const std::span<const std::byte> stream_bytes =
        stored ? data : std::span<const std::byte>(inner);
    const StreamInput stream{data.size(), stream_bytes};
    const EntryInputV2 entry{data.size(), kRecipeDglz2,
                             static_cast<std::uint8_t>(stored ? kStreamStored : 0), {},
                             {&stream, 1}};
    Result result;
    result.status = serialize_payload_v2({&entry, 1}, result.bytes);
    if (failed(result.status)) {
        result.bytes.clear();
    }
    return result;
}

[[nodiscard]] Result encode_png_recipe1(std::span<const std::byte> source,
                                        std::span<const std::byte> context,
                                        const Config& config,
                                        const dglz2::MatchFinderParams* match_finder = nullptr) noexcept try {
    std::vector<std::byte> transformed;
    const Status transform_status = transform_png_segment(source, context, transformed);
    if (failed(transform_status)) {
        return {transform_status, {}};
    }
    if (transformed.size() != source.size()) {
        return {Status::kCorrupt, {}};
    }

    bool stored = true;
    std::vector<std::byte> encoded;
    if (!transformed.empty()) {
        dglz2::Config inner_config = config.inner;
        inner_config.max_block_size =
            std::min(config.max_block_size, inner_config.max_block_size);
        dglz2::Result compressed =
            match_finder == nullptr
                ? dglz2::compress(transformed, inner_config)
                : dglz2::detail::compress_with_match_finder(transformed, inner_config,
                                                             *match_finder);
        if (compressed.ok()) {
            if (!config.store_fallback || compressed.bytes.size() < transformed.size()) {
                stored = false;
                encoded = std::move(compressed.bytes);
            }
        } else if (compressed.status != Status::kUnsupported) {
            return {compressed.status, {}};
        }
    }
    if (stored) {
        encoded = transformed;
    }
    const StreamInput stream{transformed.size(), encoded};
    const EntryInputV2 entry{
        source.size(), kRecipePngStoredDeflate,
        static_cast<std::uint8_t>(stored ? kStreamStored : 0), context, {&stream, 1}};
    Result result;
    result.status = serialize_payload_v2({&entry, 1}, result.bytes);
    if (failed(result.status)) {
        result.bytes.clear();
    }
    return result;
} catch (const std::bad_alloc&) {
    return {Status::kOutOfMemory, {}};
} catch (const std::length_error&) {
    return {Status::kOutOfMemory, {}};
}

}  // namespace
}  // namespace detail

Result compress_v2_recipe0(std::span<const std::byte> data,
                           const Config& config) noexcept {
    const Status config_status = config.validate();
    if (failed(config_status)) {
        return {config_status, {}};
    }
    return detail::encode_v2_recipe0(data, config);
}

Result detail::compress_png_segment(std::span<const std::byte> source,
                                    std::span<const std::byte> context,
                                    const Config& config) noexcept try {
    return detail::compress_png_segment_candidates(source, context, {}, config);
} catch (const std::bad_alloc&) {
    return {Status::kOutOfMemory, {}};
} catch (const std::length_error&) {
    return {Status::kOutOfMemory, {}};
}

Result detail::compress_png_segment_candidates(
    std::span<const std::byte> source, std::span<const std::byte> schema1_context,
    std::span<const std::byte> schema2_context, const Config& config) noexcept try {
    const Status config_status = config.validate();
    if (failed(config_status)) {
        return {config_status, {}};
    }
    if (source.size() > config.max_block_size ||
        source.size() > std::numeric_limits<std::uint32_t>::max()) {
        return {Status::kInvalid, {}};
    }
    Result ordinary = detail::encode_v2_recipe0(source, config);
    if (failed(ordinary.status)) {
        return ordinary;
    }
    Result best = std::move(ordinary);
    if (!schema1_context.empty()) {
        Result schema1 = detail::encode_png_recipe1(source, schema1_context, config);
        if (failed(schema1.status)) {
            return schema1;
        }
        if (schema1.bytes.size() < best.bytes.size()) {
            best = std::move(schema1);
        }
    }
    if (!schema2_context.empty()) {
        Result schema2 = detail::encode_png_recipe1(source, schema2_context, config);
        if (failed(schema2.status)) {
            return schema2;
        }
        if (schema2.bytes.size() < best.bytes.size()) {
            best = std::move(schema2);
        }
    }
    return best;
} catch (const std::bad_alloc&) {
    return {Status::kOutOfMemory, {}};
} catch (const std::length_error&) {
    return {Status::kOutOfMemory, {}};
}

Result detail::compress_png_segment_candidates_staged_max(
    std::span<const std::byte> source, std::span<const std::byte> schema1_context,
    std::span<const std::byte> schema2_context, const Config& config) noexcept try {
    const Status config_status = config.validate();
    if (failed(config_status)) {
        return {config_status, {}};
    }
    if (!config.inner.max || source.size() > config.max_block_size ||
        source.size() > std::numeric_limits<std::uint32_t>::max()) {
        return {Status::kInvalid, {}};
    }

    Config selector_config = config;
    selector_config.inner.max = false;
    Result selected = detail::compress_png_segment_candidates(
        source, schema1_context, schema2_context, selector_config);
    if (failed(selected.status)) {
        return selected;
    }

    PayloadLayoutV2 selected_layout;
    const Status layout_status =
        parse_layout_v2(selected.bytes, config.max_block_size, selected_layout);
    if (failed(layout_status)) {
        return {layout_status, {}};
    }
    if (selected_layout.entries.size() != 1) {
        return {Status::kCorrupt, {}};
    }
    const EntryRecordV2& selected_entry = selected_layout.entries.front();
    Result final;
    if (selected_entry.recipe_id == kRecipeDglz2) {
        final = detail::encode_v2_recipe0(source, config, &kStagedMaxMatchFinderParams);
    } else if (selected_entry.recipe_id == kRecipePngStoredDeflate) {
        std::span<const std::byte> selected_context;
        if (!schema1_context.empty() &&
            std::ranges::equal(selected_entry.recipe_header, schema1_context)) {
            selected_context = schema1_context;
        } else if (!schema2_context.empty() &&
                   std::ranges::equal(selected_entry.recipe_header, schema2_context)) {
            selected_context = schema2_context;
        } else {
            return {Status::kCorrupt, {}};
        }
        final = detail::encode_png_recipe1(source, selected_context, config,
                                           &kStagedMaxMatchFinderParams);
    } else {
        return {Status::kUnsupported, {}};
    }
    return final;
} catch (const std::bad_alloc&) {
    return {Status::kOutOfMemory, {}};
} catch (const std::length_error&) {
    return {Status::kOutOfMemory, {}};
}

namespace {

Result decompress_impl(std::span<const std::byte> payload, std::uint32_t expected_size,
                       const Params& params, std::uint32_t max_block_size,
                       dglz2::BlockBackend* block_backend) noexcept {
    try {
        if (max_block_size == 0 || expected_size > max_block_size) {
            return {Status::kInvalid, {}};
        }
        const dglz2::CodecParams& inner_params = params.dglz2_params;
        // The version is checked before valid(): an unknown version is a feature
        // of a later format (kUnsupported), not corruption.
        if (!dglz2::is_supported_params_version(inner_params.version)) {
            return {Status::kUnsupported, {}};
        }
        if (!inner_params.valid()) {
            return {Status::kInvalid, {}};
        }
        if (inner_params.dist_mode != 0) {
            return {Status::kUnsupported, {}};
        }

        if (payload.size() < 1) {
            return {Status::kTruncated, {}};
        }
        const std::uint8_t payload_version = std::to_integer<std::uint8_t>(payload[0]);
        if (payload_version == kPayloadVersion2) {
            detail::PayloadLayoutV2 layout;
            const Status parse_status =
                detail::parse_layout_v2(payload, max_block_size, layout);
            if (failed(parse_status)) {
                return {parse_status, {}};
            }
            std::uint64_t total_original = 0;
            for (const detail::EntryRecordV2& entry : layout.entries) {
                total_original += entry.original_size;
            }
            if (total_original != expected_size) {
                return {Status::kCorrupt, {}};
            }
            for (const detail::EntryRecordV2& entry : layout.entries) {
                if (entry.recipe_id != detail::kRecipePngStoredDeflate) {
                    continue;
                }
                const Status context_status =
                    detail::validate_png_segment_context(entry.recipe_header);
                if (failed(context_status)) {
                    return {context_status, {}};
                }
            }

            Result result;
            std::size_t cursor = layout.data_offset;
            result.bytes.reserve(expected_size);
            for (const detail::EntryRecordV2& entry : layout.entries) {
                const detail::StreamRecord& stream = entry.streams[0];
                if (cursor > payload.size() || stream.comp_size > payload.size() - cursor) {
                    return {Status::kCorrupt, {}};
                }
                const std::span<const std::byte> encoded =
                    payload.subspan(cursor, static_cast<std::size_t>(stream.comp_size));
                cursor += static_cast<std::size_t>(stream.comp_size);
                std::vector<std::byte> transformed;
                if ((entry.stream_flags & detail::kStreamStored) != 0) {
                    transformed.assign(encoded.begin(), encoded.end());
                } else {
                    dglz2::Result inner;
                    inner.bytes.resize(static_cast<std::size_t>(stream.raw_size));
                    inner.status = dglz2::decompress_into(
                        encoded, inner.bytes, inner_params, max_block_size, block_backend);
                    if (!inner.ok()) {
                        inner.bytes.clear();
                        return inner;
                    }
                    transformed = std::move(inner.bytes);
                }
                if (transformed.size() != stream.raw_size) {
                    return {Status::kCorrupt, {}};
                }
                if (entry.recipe_id == kRecipeDglz2) {
                    result.bytes.insert(result.bytes.end(), transformed.begin(), transformed.end());
                } else if (entry.recipe_id == detail::kRecipePngStoredDeflate) {
                    std::vector<std::byte> restored;
                    const Status restore_status =
                        detail::restore_png_segment(transformed, entry.recipe_header, restored);
                    if (failed(restore_status)) {
                        return {restore_status, {}};
                    }
                    if (restored.size() != entry.original_size) {
                        return {Status::kCorrupt, {}};
                    }
                    result.bytes.insert(result.bytes.end(), restored.begin(), restored.end());
                } else {
                    return {Status::kUnsupported, {}};
                }
            }
            if (cursor != layout.data_offset + layout.data_size || cursor != payload.size() ||
                result.bytes.size() != expected_size) {
                return {Status::kCorrupt, {}};
            }
            result.status = Status::kOk;
            return result;
        }
        if (payload_version != kPayloadVersion) {
            return {Status::kUnsupported, {}};
        }
        detail::PayloadLayout layout;
        const Status parse_status = detail::parse_layout(payload, max_block_size, layout);
        if (failed(parse_status)) {
            return {parse_status, {}};
        }

        std::uint64_t total_original = 0;
        for (const EntryRecord& entry : layout.entries) {
            total_original += entry.original_size;
        }
        if (total_original != expected_size) {
            return {Status::kCorrupt, {}};
        }

        Result result;
        std::size_t cursor = layout.data_offset;
        result.bytes.reserve(expected_size);
        for (const EntryRecord& entry : layout.entries) {
            for (std::uint8_t index = 0; index < entry.stream_count; ++index) {
                const StreamRecord& stream = entry.streams[index];
                // parse_layout checked the sum, but a crafted size must never
                // reach subspan: the slice has to fit before it is taken.
                if (cursor > payload.size() ||
                    stream.comp_size > payload.size() - cursor) {
                    return {Status::kCorrupt, {}};
                }
                const std::span<const std::byte> bytes =
                    payload.subspan(cursor, static_cast<std::size_t>(stream.comp_size));
                cursor += static_cast<std::size_t>(stream.comp_size);
                if ((entry.stream_flags & detail::kStreamStored) != 0) {
                    if (stream.comp_size != stream.raw_size) {
                        return {Status::kCorrupt, {}};
                    }
                    result.bytes.insert(result.bytes.end(), bytes.begin(), bytes.end());
                } else {
                    dglz2::Result inner;
                    inner.bytes.resize(static_cast<std::size_t>(stream.raw_size));
                    inner.status = dglz2::decompress_into(
                        bytes, inner.bytes, inner_params, max_block_size, block_backend);
                    if (!inner.ok()) {
                        inner.bytes.clear();
                        return inner;
                    }
                    result.bytes.insert(result.bytes.end(), inner.bytes.begin(), inner.bytes.end());
                }
            }
        }
        // parse_layout guarantees the streams cover the payload exactly; the
        // check uses data_size so a future change cannot silently break it.
        if (cursor != layout.data_offset + layout.data_size || cursor != payload.size()) {
            return {Status::kCorrupt, {}};
        }
        if (result.bytes.size() != expected_size) {
            return {Status::kCorrupt, {}};
        }
        result.status = Status::kOk;
        return result;
    } catch (const std::bad_alloc&) {
        // Includes std::bad_array_new_length.
        return {Status::kOutOfMemory, {}};
    } catch (const std::length_error&) {
        return {Status::kOutOfMemory, {}};
    }
}

}  // namespace

Result decompress(std::span<const std::byte> payload, std::uint32_t expected_size,
                  const Params& params, std::uint32_t max_block_size) noexcept {
    return decompress_impl(payload, expected_size, params, max_block_size, nullptr);
}

Result detail::decompress_with_backend(std::span<const std::byte> payload,
                                       std::uint32_t expected_size, const Params& params,
                                       std::uint32_t max_block_size,
                                       dglz2::BlockBackend* block_backend) noexcept {
    return decompress_impl(payload, expected_size, params, max_block_size, block_backend);
}

}  // namespace digamma::codec::media
