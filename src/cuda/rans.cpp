// Host side of the GPU rANS decoder: validation, arena assembly, transfers and
// status mapping. The kernel itself lives in kernels/rans_decode.cu.

#include "digamma/cuda/rans.hpp"

#if DIGAMMA_HAS_CUDA

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

#include <cuda_runtime.h>

#include "cuda_error.hpp"
#include "rans_internal.hpp"

namespace digamma::cuda {
namespace {

constexpr std::uint32_t kScaleBits = 12;
constexpr std::uint32_t kScale = 1u << kScaleBits;  // M = 4096
constexpr std::uint32_t kMaxLanes = 32;

// Local little-endian helper, matching the codec layer's frame layout.
[[nodiscard]] std::uint32_t load_u32_le(const std::byte* data) noexcept {
    std::uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
        value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(data[index]))
                 << (8 * index);
    }
    return value;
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

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
