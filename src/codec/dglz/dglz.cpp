#include "digamma/codec/dglz/dglz.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "byte_io.hpp"
#include "digamma/codec/lz/decoder.hpp"
#include "digamma/codec/lz/encoder.hpp"
#include "digamma/codec/rans/codec.hpp"
#include "digamma/codec/rans/model.hpp"
#include "digamma/codec/rans/serialize.hpp"

namespace digamma::codec::dglz {
namespace {

using lz::LzError;
using lz::LzException;
using lz::LzHeader;
using lz::LzStreams;

constexpr std::size_t kStreamCount = lz::kStreamCount;

// 256 frequencies of two bytes each.
constexpr std::size_t kTableBytes = rans::kSymbols * 2;

// One directory record per (stream, segment).
struct SegmentEntry {
    std::uint32_t raw_size = 0;
    std::uint32_t comp_size = 0;
};

[[nodiscard]] std::uint8_t stream_bit(std::size_t index) noexcept {
    return static_cast<std::uint8_t>(1u << index);
}

[[nodiscard]] std::size_t popcount(std::uint8_t mask) noexcept {
    std::size_t count = 0;
    while (mask != 0) {
        count += mask & 1u;
        mask = static_cast<std::uint8_t>(mask >> 1);
    }
    return count;
}

// Bits of streams that carry at least one symbol. The LZ header records the
// same mask, so a stream without symbols has no frequency table and no frame.
[[nodiscard]] std::uint8_t stream_mask_of(const LzStreams& streams) noexcept {
    std::uint8_t mask = 0;
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if (!streams.data[index].empty()) {
            mask = static_cast<std::uint8_t>(mask | stream_bit(index));
        }
    }
    return mask;
}

[[nodiscard]] Status build_models(const LzStreams& streams, std::uint8_t mask, const rans::Params& params,
                                  std::array<rans::FrequencyTable, kStreamCount>& tables) noexcept {
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if ((mask & stream_bit(index)) == 0) {
            continue;
        }
        const std::vector<std::byte>& stream = streams.data[index];
        std::array<std::uint64_t, rans::kSymbols> histogram{};
        for (const std::byte value : stream) {
            ++histogram[std::to_integer<std::size_t>(value)];
        }
        if (rans::normalize(histogram, static_cast<std::uint64_t>(stream.size()), params.scale,
                            tables[index].freq) != rans::Status::kOk) {
            return Status::kInvalid;
        }
        rans::build_cum(tables[index].freq, tables[index].cum);
    }
    return Status::kOk;
}

[[nodiscard]] Status from_rans_status(rans::Status status) noexcept {
    switch (status) {
        case rans::Status::kOk:
            return Status::kOk;
        case rans::Status::kTruncated:
            return Status::kTruncated;
        case rans::Status::kCorrupt:
            return Status::kCorrupt;
        case rans::Status::kInvalid:
        default:
            return Status::kInvalid;
    }
}

[[nodiscard]] Status from_lz_error(LzError error) noexcept {
    switch (error) {
        case LzError::kNone:
            return Status::kOk;
        case LzError::kTruncated:
            return Status::kTruncated;
        case LzError::kInvalidValue:
            return Status::kInvalid;
        case LzError::kDistanceOutOfRange:
        case LzError::kWindowExceeded:
        case LzError::kLengthExceeded:
        case LzError::kSizeMismatch:
        case LzError::kTrailingData:
        default:
            return Status::kCorrupt;
    }
}

}  // namespace

Result compress(std::span<const std::byte> data, const Config& config) {
    if (data.empty()) {
        return {Status::kInvalid, {}};
    }
    if (data.size() > std::numeric_limits<std::uint32_t>::max()) {
        return {Status::kInvalid, {}};
    }
    if (config.lanes == 0 || config.lanes > rans::kMaxLanes) {
        return {Status::kInvalid, {}};
    }
    if (config.segment_shift != 0 && config.segment_shift != kDefaultSegmentShift) {
        return {Status::kInvalid, {}};
    }
    if (config.max_window == 0 || config.max_window > lz::kMaxWindow) {
        return {Status::kInvalid, {}};
    }

    lz::Config lz_config = config.max ? lz::max_config() : lz::fast_config();
    lz_config.segment_shift = config.segment_shift;
    lz_config.max_window = config.max_window;

    LzHeader header = lz::make_header(data.size(), lz_config);
    const LzStreams streams = lz::encode(data, lz_config);
    header.stream_mask = stream_mask_of(streams);

    const rans::Params params;
    std::array<rans::FrequencyTable, kStreamCount> tables{};
    const Status model_status = build_models(streams, header.stream_mask, params, tables);
    if (!ok(model_status)) {
        return {model_status, {}};
    }

    // Code every (stream, segment) slice and collect the frames in the same
    // order as the directory records.
    std::vector<SegmentEntry> directory;
    directory.reserve(popcount(header.stream_mask) * static_cast<std::size_t>(header.num_segments));
    std::vector<std::byte> frames;
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if ((header.stream_mask & stream_bit(index)) == 0) {
            continue;
        }
        const std::vector<std::byte>& stream = streams.data[index];
        const std::vector<std::uint32_t>& segment_sizes = streams.segment_sizes[index];
        std::size_t offset = 0;
        for (std::uint32_t segment = 0; segment < header.num_segments; ++segment) {
            const std::uint32_t raw_size = segment_sizes[segment];
            SegmentEntry entry{raw_size, 0};
            if (raw_size != 0) {
                rans::EncoderOutput encoded;
                if (rans::encode(std::span<const std::byte>(stream.data() + offset, raw_size), tables[index],
                                 params, config.lanes, encoded) != rans::Status::kOk) {
                    return {Status::kInvalid, {}};
                }
                std::vector<std::byte> frame;
                if (rans::write_frame(encoded, raw_size, frame) != rans::Status::kOk) {
                    return {Status::kInvalid, {}};
                }
                if (frame.size() > std::numeric_limits<std::uint32_t>::max()) {
                    return {Status::kInvalid, {}};
                }
                entry.comp_size = static_cast<std::uint32_t>(frame.size());
                frames.insert(frames.end(), frame.begin(), frame.end());
            }
            directory.push_back(entry);
            offset += raw_size;
        }
        if (offset != stream.size()) {
            return {Status::kInvalid, {}};
        }
    }

    const std::vector<std::byte> header_bytes = lz::encode_header(header);
    std::vector<std::byte> out;
    out.reserve(header_bytes.size() + popcount(header.stream_mask) * kTableBytes + directory.size() * 8 +
                frames.size());
    out.insert(out.end(), header_bytes.begin(), header_bytes.end());
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if ((header.stream_mask & stream_bit(index)) == 0) {
            continue;
        }
        for (const std::uint16_t frequency : tables[index].freq) {
            std::byte encoded[2];
            detail::store_u16_le(encoded, frequency);
            out.push_back(encoded[0]);
            out.push_back(encoded[1]);
        }
    }
    for (const SegmentEntry& entry : directory) {
        std::byte encoded[8];
        detail::store_u32_le(encoded, entry.raw_size);
        detail::store_u32_le(encoded + 4, entry.comp_size);
        out.insert(out.end(), encoded, encoded + 8);
    }
    out.insert(out.end(), frames.begin(), frames.end());
    return {Status::kOk, std::move(out)};
}

Status decode_token_streams(std::span<const std::byte> payload, std::uint32_t expected_size,
                            std::uint32_t lanes, TokenBlock& out) {
    if (expected_size == 0) {
        return Status::kInvalid;
    }
    if (lanes == 0 || lanes > rans::kMaxLanes) {
        return Status::kInvalid;
    }

    const std::optional<LzHeader> parsed = lz::decode_header(payload);
    if (!parsed.has_value()) {
        return Status::kInvalid;
    }
    const LzHeader header = *parsed;
    if (header.uncompressed_size != expected_size) {
        return Status::kInvalid;
    }
    if (header.table_per_segment) {
        // DGLZ v1 codes one frequency table per stream, shared by segments.
        return Status::kUnsupported;
    }

    const rans::Params params;
    std::size_t cursor = lz::kLzHeaderSize;

    std::array<rans::FrequencyTable, kStreamCount> tables{};
    std::array<rans::DecodeTable, kStreamCount> luts{};
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if ((header.stream_mask & stream_bit(index)) == 0) {
            continue;
        }
        if (payload.size() - cursor < kTableBytes) {
            return Status::kTruncated;
        }
        for (std::size_t symbol = 0; symbol < rans::kSymbols; ++symbol) {
            tables[index].freq[symbol] = detail::load_u16_le(payload.data() + cursor + 2 * symbol);
        }
        cursor += kTableBytes;
        if (rans::total(tables[index].freq) != params.scale) {
            return Status::kInvalid;
        }
        rans::build_cum(tables[index].freq, tables[index].cum);
        if (rans::build_lut(tables[index], params.scale, luts[index]) != rans::Status::kOk) {
            return Status::kInvalid;
        }
    }

    const std::size_t stream_count = popcount(header.stream_mask);
    const std::size_t entry_count = stream_count * static_cast<std::size_t>(header.num_segments);
    if (entry_count > (payload.size() - cursor) / 8) {
        return Status::kTruncated;
    }
    std::vector<SegmentEntry> directory(entry_count);
    for (SegmentEntry& entry : directory) {
        entry.raw_size = detail::load_u32_le(payload.data() + cursor);
        entry.comp_size = detail::load_u32_le(payload.data() + cursor + 4);
        cursor += 8;
    }

    LzStreams streams;
    streams.resize_segments(header.num_segments);

    const std::size_t frame_header = 4 + 8 * static_cast<std::size_t>(lanes);
    std::size_t entry_index = 0;
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if ((header.stream_mask & stream_bit(index)) == 0) {
            continue;
        }
        std::uint64_t raw_total = 0;
        for (std::uint32_t segment = 0; segment < header.num_segments; ++segment) {
            const SegmentEntry entry = directory[entry_index++];
            if (entry.raw_size == 0) {
                if (entry.comp_size != 0) {
                    return Status::kInvalid;
                }
                continue;
            }
            // Resource bound: a valid stream never holds more raw bytes than
            // the block itself, so every size below is capped by expected_size.
            if (entry.raw_size > expected_size) {
                return Status::kInvalid;
            }
            raw_total += entry.raw_size;
            if (raw_total > expected_size) {
                return Status::kInvalid;
            }
            if (entry.comp_size < frame_header) {
                return Status::kInvalid;
            }
            if (entry.comp_size > payload.size() - cursor) {
                return Status::kTruncated;
            }

            rans::FrameView frame;
            std::size_t consumed = 0;
            const Status frame_status =
                from_rans_status(rans::read_frame(payload.subspan(cursor, entry.comp_size), lanes, frame, consumed));
            if (!ok(frame_status)) {
                return frame_status;
            }
            if (consumed != entry.comp_size) {
                return Status::kInvalid;
            }
            if (frame.raw_size != entry.raw_size) {
                return Status::kCorrupt;
            }

            std::vector<std::byte> segment_data;
            const Status decode_status = from_rans_status(rans::decode(frame.state, frame.lane_len, frame.payload,
                                                                      frame.raw_size, luts[index], params, lanes,
                                                                      segment_data));
            if (!ok(decode_status)) {
                return decode_status;
            }
            streams.data[index].insert(streams.data[index].end(), segment_data.begin(), segment_data.end());
            streams.segment_sizes[index][segment] = entry.raw_size;
            cursor += entry.comp_size;
        }
        if (raw_total == 0) {
            // A flagged stream must carry at least one symbol.
            return Status::kInvalid;
        }
    }

    if (cursor != payload.size()) {
        return Status::kCorrupt;
    }

    out.header = header;
    out.streams = std::move(streams);
    return Status::kOk;
}

Result decompress(std::span<const std::byte> payload, std::uint32_t expected_size, const Config& config) {
    TokenBlock block;
    const Status status = decode_token_streams(payload, expected_size, config.lanes, block);
    if (!ok(status)) {
        return {status, {}};
    }
    try {
        std::vector<std::byte> data =
            lz::decode_from_streams(block.streams, block.header, lz::DecodeOptions{config.max_window});
        return {Status::kOk, std::move(data)};
    } catch (const LzException& error) {
        return {from_lz_error(error.error()), {}};
    }
}

Result compress_with(std::uint8_t codec_id, std::span<const std::byte> data, const Config& config) {
    switch (codec_id) {
        case kCodecStore:
            return {Status::kOk, std::vector<std::byte>(data.begin(), data.end())};
        case kCodecDglz:
            return compress(data, config);
        default:
            return {Status::kUnsupported, {}};
    }
}

Result decompress_with(std::uint8_t codec_id, std::span<const std::byte> payload, std::uint32_t expected_size,
                       const Config& config) {
    switch (codec_id) {
        case kCodecStore:
            if (payload.size() != expected_size) {
                return {Status::kInvalid, {}};
            }
            return {Status::kOk, std::vector<std::byte>(payload.begin(), payload.end())};
        case kCodecDglz:
            return decompress(payload, expected_size, config);
        default:
            return {Status::kUnsupported, {}};
    }
}

}  // namespace digamma::codec::dglz
