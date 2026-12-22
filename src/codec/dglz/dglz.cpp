#include "digamma/codec/dglz/dglz.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "digamma/codec/detail/byte_io.hpp"
#include "digamma/codec/detail/dglz/token_block.hpp"
#include "digamma/codec/dglz/backend.hpp"
#include "digamma/codec/detail/lz/decoder.hpp"
#include "digamma/codec/detail/lz/encoder.hpp"
#include "digamma/codec/rans/codec.hpp"
#include "digamma/codec/detail/rans/encode_model.hpp"
#include "digamma/codec/detail/rans/model.hpp"
#include "digamma/codec/detail/rans/serialize.hpp"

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

// Global bound on the raw symbols of all six streams for a block of `size`
// bytes. LIT holds at most one byte per output byte, LL at most one value per
// token plus the trailing one, and ML/D0/D1/D2 exactly one byte per match;
// with at most size/3 matches (a match covers at least three bytes) the total
// is at most size + 5*(size/3) + 1 <= 3*size. The per-stream bound of `size`
// alone would allow six times that.
[[nodiscard]] constexpr std::uint64_t max_raw_symbols(std::uint32_t size) noexcept {
    return 3ull * size;
}

[[nodiscard]] std::uint8_t stream_bit(std::size_t index) noexcept {
    return static_cast<std::uint8_t>(1u << index);
}

[[nodiscard]] std::size_t popcount(std::uint8_t mask) noexcept {
    return static_cast<std::size_t>(std::popcount(mask));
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

[[nodiscard]] Status build_models(const LzStreams& streams, std::uint8_t mask, const rans::CoderParams& params,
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

Result compress_impl(std::span<const std::byte> data, const Config& config) {
    if (data.empty()) {
        return {Status::kInvalid, {}};
    }
    if (data.size() > std::numeric_limits<std::uint32_t>::max()) {
        return {Status::kInvalid, {}};
    }
    if (config.max_block_size == 0 || data.size() > config.max_block_size) {
        return {Status::kInvalid, {}};
    }
    const Status config_status = config.validate();
    if (!ok(config_status)) {
        return {config_status, {}};
    }

    lz::Config lz_config = config.max ? lz::max_config() : lz::fast_config();
    lz_config.segment_shift = config.segment_shift;
    lz_config.max_window = config.max_window;

    LzHeader header = lz::make_header(data.size(), lz_config);
    const LzStreams streams = lz::encode(data, lz_config);
    header.stream_mask = stream_mask_of(streams);

    const rans::CoderParams params;
    std::array<rans::FrequencyTable, kStreamCount> tables{};
    const Status model_status = build_models(streams, header.stream_mask, params, tables);
    if (!ok(model_status)) {
        return {model_status, {}};
    }

    // The encoder model depends only on the table and the parameters, so it is
    // built once per stream instead of once per segment.
    std::array<rans::EncodeModel, kStreamCount> encode_models{};
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if ((header.stream_mask & stream_bit(index)) == 0) {
            continue;
        }
        if (rans::build_encode_model(tables[index], params, encode_models[index]) !=
            rans::Status::kOk) {
            return {Status::kInvalid, {}};
        }
    }

    // Fixed prefix: LzHeader, the frequency tables and a zeroed directory that
    // is patched once each frame has been encoded. Frames are appended in the
    // same order as their directory records.
    const std::vector<std::byte> header_bytes = lz::encode_header(header);
    const std::size_t stream_count = popcount(header.stream_mask);
    const std::size_t entry_count = stream_count * static_cast<std::size_t>(header.num_segments);
    std::vector<std::byte> out;
    out.reserve(header_bytes.size() + stream_count * kTableBytes + entry_count * 8);
    out.insert(out.end(), header_bytes.begin(), header_bytes.end());
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if ((header.stream_mask & stream_bit(index)) == 0) {
            continue;
        }
        for (const std::uint16_t frequency : tables[index].freq) {
            std::byte encoded[2];
            store_u16_le(encoded, frequency);
            out.push_back(encoded[0]);
            out.push_back(encoded[1]);
        }
    }
    const std::size_t directory_offset = out.size();
    out.resize(directory_offset + entry_count * 8, std::byte{0});

    // Reused across segments: the per-lane regions and the frame buffer keep
    // their capacity instead of being reallocated for every segment.
    rans::EncoderOutput encoded;
    std::vector<std::byte> frame;
    std::size_t entry_index = 0;
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if ((header.stream_mask & stream_bit(index)) == 0) {
            continue;
        }
        const std::vector<std::byte>& stream = streams.data[index];
        const std::vector<std::uint32_t>& segment_sizes = streams.segment_sizes[index];
        std::size_t offset = 0;
        for (std::uint32_t segment = 0; segment < header.num_segments; ++segment) {
            const std::uint32_t raw_size = segment_sizes[segment];
            std::byte* record = out.data() + directory_offset + entry_index * 8;
            store_u32_le(record, raw_size);
            if (raw_size != 0) {
                if (rans::encode_with_model(std::span<const std::byte>(stream.data() + offset, raw_size),
                                            encode_models[index], config.lanes, encoded) !=
                    rans::Status::kOk) {
                    return {Status::kInvalid, {}};
                }
                if (rans::write_frame(encoded, raw_size, frame) != rans::Status::kOk) {
                    return {Status::kInvalid, {}};
                }
                if (frame.size() > std::numeric_limits<std::uint32_t>::max()) {
                    return {Status::kInvalid, {}};
                }
                store_u32_le(record + 4, static_cast<std::uint32_t>(frame.size()));
                // `record` is dead after this insert may reallocate `out`.
                out.insert(out.end(), frame.begin(), frame.end());
            }
            ++entry_index;
            offset += raw_size;
        }
        if (offset != stream.size()) {
            return {Status::kInvalid, {}};
        }
    }
    if (entry_index != entry_count) {
        return {Status::kInvalid, {}};
    }
    return {Status::kOk, std::move(out)};
}

Status decode_token_streams_impl(std::span<const std::byte> payload, std::uint32_t expected_size,
                                 std::uint32_t lanes, std::uint32_t max_block_size,
                                 RansBackend* rans_backend, std::uint32_t min_accel_payload,
                                 std::uint64_t min_accel_raw, TokenBlock& out) {
    if (expected_size == 0 || max_block_size == 0 || expected_size > max_block_size) {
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

    const rans::CoderParams params;
    std::size_t cursor = lz::kLzHeaderSize;

    std::array<rans::FrequencyTable, kStreamCount> tables{};
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if ((header.stream_mask & stream_bit(index)) == 0) {
            continue;
        }
        if (payload.size() - cursor < kTableBytes) {
            return Status::kTruncated;
        }
        for (std::size_t symbol = 0; symbol < rans::kSymbols; ++symbol) {
            tables[index].freq[symbol] = load_u16_le(payload.data() + cursor + 2 * symbol);
        }
        cursor += kTableBytes;
        if (rans::total(tables[index].freq) != params.scale) {
            return Status::kInvalid;
        }
        rans::build_cum(tables[index].freq, tables[index].cum);
    }

    const std::size_t entry_count = popcount(header.stream_mask) * static_cast<std::size_t>(header.num_segments);
    if (entry_count > (payload.size() - cursor) / 8) {
        return Status::kTruncated;
    }
    std::vector<SegmentEntry> directory(entry_count);
    for (SegmentEntry& entry : directory) {
        entry.raw_size = load_u32_le(payload.data() + cursor);
        entry.comp_size = load_u32_le(payload.data() + cursor + 4);
        cursor += 8;
    }

    LzStreams streams;
    streams.resize_segments(header.num_segments);

    // First pass over the directory: validate every record (raw sizes, the
    // global raw budget and each frame size) before anything is reserved. A
    // corrupt payload must not trigger the reserves below.
    const std::size_t frame_header = 4 + 8 * static_cast<std::size_t>(lanes);
    std::array<std::uint64_t, kStreamCount> stream_sizes{};
    std::uint64_t raw_budget = 0;
    std::size_t entry_index = 0;
    std::size_t frame_cursor = cursor;  // first byte after the directory
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if ((header.stream_mask & stream_bit(index)) == 0) {
            continue;
        }
        std::uint64_t stream_total = 0;
        for (std::uint32_t segment = 0; segment < header.num_segments; ++segment) {
            const SegmentEntry entry = directory[entry_index++];
            if (entry.raw_size == 0 && entry.comp_size != 0) {
                return Status::kInvalid;
            }
            if (entry.raw_size > expected_size) {
                return Status::kInvalid;
            }
            stream_total += entry.raw_size;
            if (stream_total > expected_size) {
                return Status::kInvalid;
            }
            raw_budget += entry.raw_size;
            if (raw_budget > max_raw_symbols(expected_size)) {
                return Status::kInvalid;
            }
            if (entry.raw_size != 0) {
                if (entry.comp_size < frame_header) {
                    return Status::kInvalid;
                }
                if (entry.comp_size > payload.size() - frame_cursor) {
                    return Status::kTruncated;
                }
                frame_cursor += entry.comp_size;
            }
        }
        if (stream_total == 0) {
            // A flagged stream must carry at least one symbol.
            return Status::kInvalid;
        }
        stream_sizes[index] = stream_total;
    }
    if (frame_cursor != payload.size()) {
        return Status::kCorrupt;  // bytes after the last frame
    }
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if ((header.stream_mask & stream_bit(index)) != 0) {
            streams.data[index].reserve(static_cast<std::size_t>(stream_sizes[index]));
        }
    }

    // Second pass: build the backend job. The streams are laid out one after
    // another in one block buffer, so every frame has a fixed output offset.
    // Each frame is already cross-checked with its directory record.
    std::vector<RansFrameJob> frames;
    frames.reserve(entry_count);
    std::uint64_t total_raw = 0;
    entry_index = 0;
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if ((header.stream_mask & stream_bit(index)) == 0) {
            continue;
        }
        for (std::uint32_t segment = 0; segment < header.num_segments; ++segment) {
            const SegmentEntry entry = directory[entry_index++];
            if (entry.raw_size == 0) {
                continue;  // comp_size is 0, checked in the first pass
            }
            if (entry.comp_size < frame_header) {
                return Status::kInvalid;
            }
            if (entry.comp_size > payload.size() - cursor) {
                return Status::kTruncated;
            }
            const std::span<const std::byte> frame = payload.subspan(cursor, entry.comp_size);
            if (load_u32_le(frame.data()) != entry.raw_size) {
                return Status::kCorrupt;
            }
            if (total_raw + entry.raw_size > std::numeric_limits<std::uint32_t>::max()) {
                // The seam addresses the block buffer with u32 offsets. This is
                // unreachable under the default 1 GiB block limit (total <= 3N).
                return Status::kInvalid;
            }
            frames.push_back(RansFrameJob{static_cast<std::uint32_t>(index), entry.raw_size,
                                          static_cast<std::uint32_t>(total_raw), frame});
            total_raw += entry.raw_size;
            cursor += entry.comp_size;
        }
    }

    if (cursor != payload.size()) {
        return Status::kCorrupt;
    }

    // Decode every frame into one block buffer, then split it back into the
    // six streams. The accelerated backend is optional; the CPU backend is the
    // reference and always produces the same bytes.
    std::vector<std::byte> token_buffer(static_cast<std::size_t>(total_raw));
    const std::span<std::byte> token_span(token_buffer);
    const RansDecodeJob job{lanes, std::span<const rans::FrequencyTable>(tables), frames, total_raw};

    RansDecodeOutcome outcome{RansBackendError::kOk, Status::kOk};
    bool accelerated = rans_backend != nullptr && payload.size() >= min_accel_payload &&
                       total_raw >= min_accel_raw;
    if (accelerated) {
        try {
            outcome = rans_backend->decode(job, token_span);
        } catch (...) {
            // The backend contract (backend.hpp) says decode() must not throw.
            // If an implementation breaks it, treat that as a backend failure
            // and redo the block on the CPU instead of letting the exception
            // escape through this supposedly non-throwing seam.
            outcome = RansDecodeOutcome{RansBackendError::kDeviceError, Status::kOk};
        }
        if (outcome.error != RansBackendError::kOk) {
            // Declined or failed: redo the block on the CPU. A data error
            // (kOk with a bad status) is never retried.
            accelerated = false;
        }
    }
    if (!accelerated) {
        // One CPU backend per thread, reused across blocks: its LUTs and
        // scratch buffers keep their capacity. It resets its per-call state.
        static thread_local const std::unique_ptr<RansBackend> cpu = make_cpu_rans_backend();
        outcome = cpu->decode(job, token_span);
        if (outcome.error != RansBackendError::kOk) {
            return Status::kInvalid;
        }
    }
    if (!ok(outcome.status)) {
        return outcome.status;
    }

    entry_index = 0;
    std::size_t offset = 0;
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if ((header.stream_mask & stream_bit(index)) == 0) {
            continue;
        }
        for (std::uint32_t segment = 0; segment < header.num_segments; ++segment) {
            streams.segment_sizes[index][segment] = directory[entry_index++].raw_size;
        }
        const std::size_t stream_size = static_cast<std::size_t>(stream_sizes[index]);
        streams.data[index].insert(streams.data[index].end(), token_buffer.begin() + static_cast<std::ptrdiff_t>(offset),
                                   token_buffer.begin() + static_cast<std::ptrdiff_t>(offset + stream_size));
        offset += stream_size;
    }
    if (offset != token_buffer.size()) {
        return Status::kCorrupt;
    }

    out.header = header;
    out.streams = std::move(streams);
    return Status::kOk;
}

Result decompress_impl(std::span<const std::byte> payload, std::uint32_t expected_size, const Config& config) {
    const Status config_status = config.validate();
    if (!ok(config_status)) {
        return {config_status, {}};
    }
    if (expected_size > config.max_block_size) {
        return {Status::kInvalid, {}};
    }

    TokenBlock block;
    const Status status = decode_token_streams(payload, expected_size, config, block);
    if (!ok(status)) {
        return {status, {}};
    }
    // The same reconstruction (and window limit) as decompress_into().
    std::vector<std::byte> data;
    const Status reconstructed = reconstruct(block, data, config.max_window);
    if (!ok(reconstructed)) {
        return {reconstructed, {}};
    }
    return {Status::kOk, std::move(data)};
}

}  // namespace

Result compress(std::span<const std::byte> data, const Config& config) {
    try {
        return compress_impl(data, config);
    } catch (const std::bad_alloc&) {
        return {Status::kOutOfMemory, {}};
    }
}

Status decode_token_streams(std::span<const std::byte> payload, std::uint32_t expected_size,
                            const Config& config, TokenBlock& out) {
    try {
        return decode_token_streams_impl(payload, expected_size, config.lanes, config.max_block_size,
                                         config.rans_backend, config.min_accel_payload,
                                         config.min_accel_raw, out);
    } catch (const std::bad_alloc&) {
        return Status::kOutOfMemory;
    }
}

Status decode_token_streams(std::span<const std::byte> payload, std::uint32_t expected_size,
                            std::uint32_t lanes, TokenBlock& out, std::uint32_t max_block_size) {
    Config config;
    config.lanes = lanes;
    config.max_block_size = max_block_size;
    return decode_token_streams(payload, expected_size, config, out);
}

Result decompress(std::span<const std::byte> payload, std::uint32_t expected_size, const Config& config) {
    try {
        return decompress_impl(payload, expected_size, config);
    } catch (const std::bad_alloc&) {
        return {Status::kOutOfMemory, {}};
    }
}

Result compress_with(std::uint8_t codec_id, std::span<const std::byte> data, const Config& config) {
    try {
        switch (codec_id) {
            case kCodecStore:
                return {Status::kOk, std::vector<std::byte>(data.begin(), data.end())};
            case kCodecDglz:
                return compress(data, config);
            default:
                return {Status::kUnsupported, {}};
        }
    } catch (const std::bad_alloc&) {
        return {Status::kOutOfMemory, {}};
    }
}

Result decompress_with(std::uint8_t codec_id, std::span<const std::byte> payload, std::uint32_t expected_size,
                       const Config& config) {
    try {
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
    } catch (const std::bad_alloc&) {
        return {Status::kOutOfMemory, {}};
    }
}

Status decompress_into(std::span<const std::byte> payload, std::span<std::byte> out,
                       const Config& config) noexcept {
    if (out.size() > std::numeric_limits<std::uint32_t>::max()) {
        return Status::kInvalid;
    }
    const Status config_status = config.validate();
    if (!ok(config_status)) {
        return config_status;
    }
    // Entropy decoding still builds its token streams, but the block itself is
    // reconstructed straight into the caller's buffer: no full-size
    // intermediate output.
    TokenBlock block;
    const Status status =
        decode_token_streams(payload, static_cast<std::uint32_t>(out.size()), config, block);
    if (!ok(status)) {
        return status;
    }
    return from_lz_error(lz::decode_from_streams_into(
        block.streams, block.header, lz::DecodeOptions{config.max_window}, out));
}

Status compress_into(std::span<const std::byte> data, std::span<std::byte> out, std::size_t& written,
                     const Config& config) noexcept {
    try {
        // The block is compressed exactly once. If `out` is too small the
        // caller learns the required size through `written` and retries.
        const Result result = compress(data, config);
        if (!result.ok()) {
            return result.status;
        }
        written = result.bytes.size();
        if (written > out.size()) {
            return Status::kInvalid;  // caller retries with a larger buffer
        }
        std::copy(result.bytes.begin(), result.bytes.end(), out.begin());
        return Status::kOk;
    } catch (const std::bad_alloc&) {
        return Status::kOutOfMemory;
    }
}

Status reconstruct(const TokenBlock& block, std::vector<std::byte>& out, std::uint32_t max_window) {
    try {
        out = lz::decode_from_streams(block.streams, block.header, lz::DecodeOptions{max_window});
        return Status::kOk;
    } catch (const LzException& error) {
        return from_lz_error(error.error());
    } catch (const std::bad_alloc&) {
        return Status::kOutOfMemory;
    }
}

CodecParams params_of(const Config& config) noexcept {
    CodecParams params;
    if (!ok(config.validate())) {
        // No silent narrowing: an invalid configuration maps to a parameter
        // block that decode_params() rejects (lanes 0 is never valid).
        params.lanes = 0;
        return params;
    }
    params.version = kCodecParamsVersion;
    params.lanes = static_cast<std::uint8_t>(config.lanes);  // validated 1..32
    params.flags = kFlagLz;
    params.segment_shift = config.segment_shift;
    params.min_match = kMinMatch;
    params.substream_size = kDefaultSubstreamSize;
    params.max_match = kDefaultMaxMatch;
    params.window = config.max_window == lz::kMaxWindow ? 0u : config.max_window;
    return params;
}

Result decompress(std::span<const std::byte> payload, std::uint32_t expected_size,
                  const CodecParams& params, std::uint32_t max_block_size) {
    if (params.version != kCodecParamsVersion) {
        // Same error domain as decode_params(): an unknown version belongs to
        // a later format and is a feature, not corruption.
        return {Status::kUnsupported, {}};
    }
    if (!params.valid()) {
        return {Status::kInvalid, {}};
    }
    Config config;
    config.lanes = params.lanes;
    config.segment_shift = params.segment_shift;
    config.max_window = params.window == 0 ? lz::kMaxWindow : params.window;
    config.max_block_size = max_block_size;
    return decompress(payload, expected_size, config);
}

}  // namespace digamma::codec::dglz
