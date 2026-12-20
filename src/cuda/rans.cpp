// Host side of the GPU rANS decoder: validation, arena assembly, transfers and
// status mapping. The kernel itself lives in kernels/rans_decode.cu.

#include "digamma/cuda/rans.hpp"

#if DIGAMMA_HAS_CUDA

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

#include <cuda_runtime.h>

// Same reciprocal scheme as the CPU encoder (header only, no link dependency).
#include "digamma/codec/rans/reciprocal.hpp"
#include "cuda_error.hpp"
#include "rans_internal.hpp"

namespace digamma::cuda {
namespace {

constexpr std::uint32_t kScaleBits = 12;
constexpr std::uint32_t kScale = 1u << kScaleBits;  // M = 4096
constexpr std::uint32_t kMaxLanes = 32;

// Local little-endian helpers, matching the codec layer's frame layout.
[[nodiscard]] std::uint32_t load_u32_le(const std::byte* data) noexcept {
    std::uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
        value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(data[index]))
                 << (8 * index);
    }
    return value;
}

void store_u32_le(std::byte* out, std::uint32_t value) noexcept {
    for (int index = 0; index < 4; ++index) {
        out[index] = static_cast<std::byte>((value >> (8 * index)) & 0xFFu);
    }
}

}  // namespace

const char* to_string(RansStatus status) noexcept {
    switch (status) {
        case RansStatus::kOk:
            return "ok";
        case RansStatus::kTruncated:
            return "truncated";
        case RansStatus::kCorrupt:
            return "corrupt";
    }
    return "unknown status";
}

core::Result<RansDecodeStats, core::ResourceError> rans_decode_frames(
    const std::uint16_t freq[256],
    std::uint32_t lanes,
    std::span<const RansFrameView> frames,
    std::span<std::byte> output,
    Stream& stream) {
    // --- Validation --------------------------------------------------------
    if (freq == nullptr || lanes == 0 || lanes > kMaxLanes) {
        return core::ResourceError::kInvalidArgument;
    }
    std::uint32_t freq_sum = 0;
    for (int symbol = 0; symbol < 256; ++symbol) {
        freq_sum += freq[symbol];
    }
    if (freq_sum != kScale) {
        return core::ResourceError::kInvalidArgument;
    }

    const std::size_t header_stride = 4 + 8 * static_cast<std::size_t>(lanes);
    if (frames.size() > std::numeric_limits<std::uint32_t>::max() ||
        output.size() > std::numeric_limits<std::uint32_t>::max()) {
        return core::ResourceError::kInvalidArgument;
    }

    std::uint64_t total_raw = 0;
    std::uint64_t total_payload = 0;
    for (const RansFrameView& frame : frames) {
        if (frame.raw_size == 0 || frame.header.size() < header_stride) {
            return core::ResourceError::kInvalidArgument;
        }
        if (load_u32_le(frame.header.data()) != frame.raw_size) {
            return core::ResourceError::kInvalidArgument;  // descriptor and header disagree
        }
        std::uint64_t lane_total = 0;
        for (std::uint32_t lane = 0; lane < lanes; ++lane) {
            lane_total += load_u32_le(frame.header.data() + 4 + 4 * lanes + 4 * lane);
        }
        if (lane_total != frame.payload.size()) {
            return core::ResourceError::kInvalidArgument;
        }
        if (static_cast<std::uint64_t>(frame.out_offset) + frame.raw_size > output.size()) {
            return core::ResourceError::kInvalidArgument;
        }
        total_raw += frame.raw_size;
        total_payload += frame.payload.size();
    }
    if (total_raw != output.size()) {
        return core::ResourceError::kInvalidArgument;
    }
    const std::uint64_t header_bytes = static_cast<std::uint64_t>(frames.size()) * header_stride;
    if (total_payload > std::numeric_limits<std::uint32_t>::max() ||
        header_bytes > std::numeric_limits<std::uint32_t>::max()) {
        return core::ResourceError::kInvalidArgument;
    }

    // Frames must not overlap: with the total matching the output size, a
    // disjoint set covers it exactly.
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    ranges.reserve(frames.size());
    for (const RansFrameView& frame : frames) {
        ranges.emplace_back(frame.out_offset,
                            static_cast<std::uint64_t>(frame.out_offset) + frame.raw_size);
    }
    std::sort(ranges.begin(), ranges.end());
    for (std::size_t index = 1; index < ranges.size(); ++index) {
        if (ranges[index].first < ranges[index - 1].second) {
            return core::ResourceError::kInvalidArgument;
        }
    }

    if (frames.empty()) {
        return RansDecodeStats{};  // nothing to decode; output is empty too
    }

    // --- Staging arenas ----------------------------------------------------
    std::vector<std::uint32_t> header_arena(header_bytes / 4, 0);
    std::vector<detail::RansFrameDesc> descriptors(frames.size());
    std::vector<std::uint8_t> payload_arena(total_payload);
    std::uint32_t payload_offset = 0;
    for (std::size_t index = 0; index < frames.size(); ++index) {
        const RansFrameView& frame = frames[index];
        std::memcpy(header_arena.data() + index * header_stride / 4, frame.header.data(),
                    header_stride);
        if (!frame.payload.empty()) {
            std::memcpy(payload_arena.data() + payload_offset, frame.payload.data(),
                        frame.payload.size());
        }
        descriptors[index] = detail::RansFrameDesc{
            static_cast<std::uint32_t>(index * header_stride),
            payload_offset,
            frame.out_offset,
            frame.raw_size,
        };
        payload_offset += static_cast<std::uint32_t>(frame.payload.size());
    }

    // --- Device buffers ----------------------------------------------------
    core::Result<DeviceBuffer, core::ResourceError> frequency_buffer =
        DeviceBuffer::allocate(256 * sizeof(std::uint16_t));
    if (!frequency_buffer) {
        return frequency_buffer.error();
    }
    core::Result<DeviceBuffer, core::ResourceError> header_buffer =
        DeviceBuffer::allocate(header_bytes);
    if (!header_buffer) {
        return header_buffer.error();
    }
    core::Result<DeviceBuffer, core::ResourceError> descriptor_buffer =
        DeviceBuffer::allocate(descriptors.size() * sizeof(detail::RansFrameDesc));
    if (!descriptor_buffer) {
        return descriptor_buffer.error();
    }
    // At least one byte so the kernel never forms a pointer from nullptr, even
    // when every lane region is empty.
    core::Result<DeviceBuffer, core::ResourceError> payload_buffer =
        DeviceBuffer::allocate(total_payload > 0 ? total_payload : 1);
    if (!payload_buffer) {
        return payload_buffer.error();
    }
    core::Result<DeviceBuffer, core::ResourceError> output_buffer =
        DeviceBuffer::allocate(output.size());
    if (!output_buffer) {
        return output_buffer.error();
    }
    core::Result<DeviceBuffer, core::ResourceError> status_buffer =
        DeviceBuffer::allocate(frames.size());
    if (!status_buffer) {
        return status_buffer.error();
    }
    core::Result<PinnedBuffer, core::ResourceError> status_host =
        PinnedBuffer::allocate(frames.size());
    if (!status_host) {
        return status_host.error();
    }

    // --- Transfers, launch, read-back --------------------------------------
    const auto copy_up = [&](void* destination, const void* source, std::size_t bytes) {
        return copy_h2d_async(destination, source, bytes, stream.handle());
    };
    const std::size_t descriptor_bytes = descriptors.size() * sizeof(detail::RansFrameDesc);
    if (core::Result<void, core::ResourceError> status =
            copy_up(frequency_buffer.value().data(), freq, 256 * sizeof(std::uint16_t));
        !status) {
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status =
            copy_up(header_buffer.value().data(), header_arena.data(), header_bytes);
        !status) {
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status =
            copy_up(descriptor_buffer.value().data(), descriptors.data(), descriptor_bytes);
        !status) {
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status =
            copy_up(payload_buffer.value().data(), payload_arena.data(), payload_arena.size());
        !status) {
        return status.error();
    }

    detail::RansLaunchArgs args;
    args.freq = static_cast<const std::uint16_t*>(frequency_buffer.value().data());
    args.lanes = lanes;
    args.frames = static_cast<const detail::RansFrameDesc*>(descriptor_buffer.value().data());
    args.frame_count = static_cast<std::uint32_t>(frames.size());
    args.header_arena = static_cast<const std::uint32_t*>(header_buffer.value().data());
    args.payload_arena = static_cast<const std::uint8_t*>(payload_buffer.value().data());
    args.output = static_cast<std::uint8_t*>(output_buffer.value().data());
    args.statuses = static_cast<std::uint8_t*>(status_buffer.value().data());
    args.stream = stream.handle();
    if (const cudaError_t status = detail::rans_decode_launch(args); status != cudaSuccess) {
        return detail::to_resource_error(status);
    }

    if (core::Result<void, core::ResourceError> status =
            copy_d2h_async(status_buffer.value().data(), status_host.value().data(),
                           frames.size(), stream.handle());
        !status) {
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status =
            copy_d2h_async(output_buffer.value().data(), output.data(), output.size(),
                           stream.handle());
        !status) {
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status = stream.synchronize(); !status) {
        return status.error();
    }

    // --- Status mapping ----------------------------------------------------
    RansDecodeStats stats;
    stats.frames = frames.size();
    stats.symbols = total_raw;
    bool truncated = false;
    bool corrupt = false;
    const auto* codes = static_cast<const std::uint8_t*>(status_host.value().data());
    for (std::size_t index = 0; index < frames.size(); ++index) {
        if (codes[index] == 0) {
            stats.bytes_out += frames[index].raw_size;
            continue;
        }
        ++stats.failed_frames;
        if (codes[index] == 1) {
            truncated = true;
        } else {
            corrupt = true;  // 2, or anything unexpected from a broken device buffer
        }
    }
    stats.status = truncated ? RansStatus::kTruncated
                             : (corrupt ? RansStatus::kCorrupt : RansStatus::kOk);
    return stats;
}

core::Result<RansEncodeStats, core::ResourceError> rans_encode_frames(
    const std::uint16_t freq[256],
    std::uint32_t lanes,
    std::span<const RansEncodeInput> frames,
    std::span<std::byte> payload_out,
    Stream& stream) {
    // --- Validation --------------------------------------------------------
    if (freq == nullptr || lanes == 0 || lanes > kMaxLanes) {
        return core::ResourceError::kInvalidArgument;
    }
    std::uint32_t freq_sum = 0;
    for (int symbol = 0; symbol < 256; ++symbol) {
        freq_sum += freq[symbol];
    }
    if (freq_sum != kScale) {
        return core::ResourceError::kInvalidArgument;
    }
    if (frames.size() > std::numeric_limits<std::uint32_t>::max() ||
        payload_out.size() > std::numeric_limits<std::uint32_t>::max() ||
        static_cast<std::uint64_t>(frames.size()) * lanes >
            std::numeric_limits<std::uint32_t>::max()) {
        return core::ResourceError::kInvalidArgument;
    }

    const std::size_t header_stride = 4 + 8 * static_cast<std::size_t>(lanes);
    std::uint64_t total_symbols = 0;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> slots;
    slots.reserve(frames.size());
    for (const RansEncodeInput& frame : frames) {
        if (frame.symbols.empty()) {
            return core::ResourceError::kInvalidArgument;  // empty frames are rejected
        }
        if (frame.symbols.size() > std::numeric_limits<std::uint32_t>::max()) {
            return core::ResourceError::kInvalidArgument;
        }
        // Worst case per frame: the header plus two payload bytes per symbol.
        const std::uint64_t slot_end = static_cast<std::uint64_t>(frame.out_offset) +
                                       header_stride + 2 * frame.symbols.size();
        if (slot_end > payload_out.size()) {
            return core::ResourceError::kInvalidArgument;
        }
        slots.emplace_back(frame.out_offset, slot_end);
        total_symbols += frame.symbols.size();
    }
    if (total_symbols > std::numeric_limits<std::uint32_t>::max()) {
        return core::ResourceError::kInvalidArgument;
    }
    std::sort(slots.begin(), slots.end());
    for (std::size_t index = 1; index < slots.size(); ++index) {
        if (slots[index].first < slots[index - 1].second) {
            return core::ResourceError::kInvalidArgument;
        }
    }
    if (frames.empty()) {
        return RansEncodeStats{};
    }

    // --- Staging -----------------------------------------------------------
    // Same reciprocal scheme as the CPU encoder; 0 marks "not needed".
    std::array<std::uint32_t, 256> magic{};
    for (std::size_t symbol = 0; symbol < magic.size(); ++symbol) {
        if (freq[symbol] > 1) {
            magic[symbol] = codec::rans::make_reciprocal(freq[symbol]).magic;
        }
    }

    std::vector<std::uint8_t> symbol_arena(total_symbols);
    std::vector<detail::RansEncodeDesc> descriptors(frames.size());
    std::uint32_t symbol_offset = 0;
    for (std::size_t index = 0; index < frames.size(); ++index) {
        const RansEncodeInput& frame = frames[index];
        std::memcpy(symbol_arena.data() + symbol_offset, frame.symbols.data(),
                    frame.symbols.size());
        descriptors[index] = detail::RansEncodeDesc{
            symbol_offset, frame.out_offset, static_cast<std::uint32_t>(frame.symbols.size()), 0};
        symbol_offset += static_cast<std::uint32_t>(frame.symbols.size());
    }

    const std::size_t lane_entries = frames.size() * lanes;
    const std::size_t lane_bytes = lane_entries * sizeof(std::uint32_t);

    core::Result<DeviceBuffer, core::ResourceError> frequency_buffer =
        DeviceBuffer::allocate(256 * sizeof(std::uint16_t));
    if (!frequency_buffer) {
        return frequency_buffer.error();
    }
    core::Result<DeviceBuffer, core::ResourceError> magic_buffer =
        DeviceBuffer::allocate(magic.size() * sizeof(std::uint32_t));
    if (!magic_buffer) {
        return magic_buffer.error();
    }
    core::Result<DeviceBuffer, core::ResourceError> symbol_buffer =
        DeviceBuffer::allocate(total_symbols);
    if (!symbol_buffer) {
        return symbol_buffer.error();
    }
    core::Result<DeviceBuffer, core::ResourceError> descriptor_buffer =
        DeviceBuffer::allocate(descriptors.size() * sizeof(detail::RansEncodeDesc));
    if (!descriptor_buffer) {
        return descriptor_buffer.error();
    }
    core::Result<DeviceBuffer, core::ResourceError> payload_buffer =
        DeviceBuffer::allocate(payload_out.size());
    if (!payload_buffer) {
        return payload_buffer.error();
    }
    core::Result<DeviceBuffer, core::ResourceError> states_buffer =
        DeviceBuffer::allocate(lane_bytes);
    if (!states_buffer) {
        return states_buffer.error();
    }
    core::Result<DeviceBuffer, core::ResourceError> lengths_buffer =
        DeviceBuffer::allocate(lane_bytes);
    if (!lengths_buffer) {
        return lengths_buffer.error();
    }
    core::Result<DeviceBuffer, core::ResourceError> error_buffer =
        DeviceBuffer::allocate(sizeof(std::uint32_t));
    if (!error_buffer) {
        return error_buffer.error();
    }
    core::Result<PinnedBuffer, core::ResourceError> states_host =
        PinnedBuffer::allocate(lane_bytes);
    if (!states_host) {
        return states_host.error();
    }
    core::Result<PinnedBuffer, core::ResourceError> lengths_host =
        PinnedBuffer::allocate(lane_bytes);
    if (!lengths_host) {
        return lengths_host.error();
    }
    core::Result<PinnedBuffer, core::ResourceError> error_host =
        PinnedBuffer::allocate(sizeof(std::uint32_t));
    if (!error_host) {
        return error_host.error();
    }

    // --- Transfers, launch, read-back --------------------------------------
    const auto copy_up = [&](void* destination, const void* source, std::size_t bytes) {
        return copy_h2d_async(destination, source, bytes, stream.handle());
    };
    const std::uint32_t zero = 0;
    if (core::Result<void, core::ResourceError> status =
            copy_up(frequency_buffer.value().data(), freq, 256 * sizeof(std::uint16_t));
        !status) {
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status =
            copy_up(magic_buffer.value().data(), magic.data(), magic.size() * sizeof(std::uint32_t));
        !status) {
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status =
            copy_up(symbol_buffer.value().data(), symbol_arena.data(), symbol_arena.size());
        !status) {
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status =
            copy_up(descriptor_buffer.value().data(), descriptors.data(),
                    descriptors.size() * sizeof(detail::RansEncodeDesc));
        !status) {
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status =
            copy_up(error_buffer.value().data(), &zero, sizeof(zero));
        !status) {
        return status.error();
    }

    detail::RansEncodeLaunchArgs args;
    args.freq = static_cast<const std::uint16_t*>(frequency_buffer.value().data());
    args.magic = static_cast<const std::uint32_t*>(magic_buffer.value().data());
    args.lanes = lanes;
    args.frames = static_cast<const detail::RansEncodeDesc*>(descriptor_buffer.value().data());
    args.frame_count = static_cast<std::uint32_t>(frames.size());
    args.symbols = static_cast<const std::uint8_t*>(symbol_buffer.value().data());
    args.payload = static_cast<std::uint8_t*>(payload_buffer.value().data());
    args.states = static_cast<std::uint32_t*>(states_buffer.value().data());
    args.lengths = static_cast<std::uint32_t*>(lengths_buffer.value().data());
    args.error = static_cast<std::uint32_t*>(error_buffer.value().data());
    args.stream = stream.handle();
    if (const cudaError_t status = detail::rans_encode_launch(args); status != cudaSuccess) {
        return detail::to_resource_error(status);
    }

    if (core::Result<void, core::ResourceError> status =
            copy_d2h_async(states_buffer.value().data(), states_host.value().data(), lane_bytes,
                           stream.handle());
        !status) {
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status =
            copy_d2h_async(lengths_buffer.value().data(), lengths_host.value().data(), lane_bytes,
                           stream.handle());
        !status) {
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status =
            copy_d2h_async(error_buffer.value().data(), error_host.value().data(),
                           sizeof(std::uint32_t), stream.handle());
        !status) {
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status = stream.synchronize(); !status) {
        return status.error();
    }

    const std::uint32_t error_code =
        *static_cast<const std::uint32_t*>(error_host.value().data());
    if (error_code != 0) {
        // Bit 1 is a symbol with a zero frequency (invalid input); the other
        // bits mean the two kernel passes disagreed (a bug).
        return (error_code & 1u) != 0 ? core::ResourceError::kInvalidArgument
                                     : core::ResourceError::kDeviceError;
    }

    // Copy only the written regions back: the lengths are known now, and the
    // rest of the caller's slots is left untouched.
    const auto* lengths_ready = static_cast<const std::uint32_t*>(lengths_host.value().data());
    for (std::size_t index = 0; index < frames.size(); ++index) {
        std::uint64_t region_total = 0;
        for (std::uint32_t lane = 0; lane < lanes; ++lane) {
            region_total += lengths_ready[index * lanes + lane];
        }
        if (region_total == 0) {
            continue;
        }
        const std::size_t start =
            static_cast<std::size_t>(frames[index].out_offset) + header_stride;
        if (core::Result<void, core::ResourceError> status = copy_d2h_async(
                static_cast<const std::uint8_t*>(payload_buffer.value().data()) + start,
                payload_out.data() + start, region_total, stream.handle());
            !status) {
            return status.error();
        }
    }
    if (core::Result<void, core::ResourceError> status = stream.synchronize(); !status) {
        return status.error();
    }

    // --- Header assembly and statistics -----------------------------------
    RansEncodeStats stats;
    stats.frames = frames.size();
    stats.symbols = total_symbols;
    const auto* states = static_cast<const std::uint32_t*>(states_host.value().data());
    const auto* lengths = lengths_ready;
    for (std::size_t index = 0; index < frames.size(); ++index) {
        const RansEncodeInput& frame = frames[index];
        std::byte* header = payload_out.data() + frame.out_offset;
        store_u32_le(header, static_cast<std::uint32_t>(frame.symbols.size()));
        std::uint64_t region_total = 0;
        for (std::uint32_t lane = 0; lane < lanes; ++lane) {
            const std::size_t entry = index * lanes + lane;
            store_u32_le(header + 4 + 4 * lane, states[entry]);
            store_u32_le(header + 4 + 4 * lanes + 4 * lane, lengths[entry]);
            region_total += lengths[entry];
        }
        stats.bytes_out += header_stride + region_total;
    }
    return stats;
}

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
