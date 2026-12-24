// Host side of the GPU rANS decoder and encoder: validation, arena assembly,
// transfers, status mapping and the reusable workspace. The kernels live in
// kernels/rans_decode.cu and kernels/rans_encode.cu.

#include "digamma/cuda/rans.hpp"

#if DIGAMMA_HAS_CUDA

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

#include <cuda_runtime.h>

// Same reciprocal scheme as the CPU encoder (header only, no link dependency).
#include "digamma/codec/detail/rans/reciprocal.hpp"
#include "cuda_error.hpp"
#include "rans_internal.hpp"

namespace digamma::cuda {
namespace {

constexpr std::uint32_t kScaleBits = 12;
constexpr std::uint32_t kScale = 1u << kScaleBits;  // M = 4096
constexpr std::uint32_t kMaxLanes = 32;
constexpr std::uint32_t kLowerBound = 1u << 23;   // L
constexpr std::uint32_t kStateLimit = kLowerBound << 8;  // states must be < 2^31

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

// Frames grouped by table index (stable, so equal tables keep the caller's
// order), then split into CTA-sized slices. A CTA never mixes tables.
struct FramePlan {
    std::vector<std::uint32_t> order;  // kernel position -> caller frame index
    std::vector<detail::RansBlockDesc> blocks;
};

[[nodiscard]] FramePlan plan_frames(std::span<const std::uint32_t> table_index,
                                    std::uint32_t lanes, int block_size) {
    FramePlan plan;
    plan.order.resize(table_index.size());
    for (std::size_t index = 0; index < plan.order.size(); ++index) {
        plan.order[index] = static_cast<std::uint32_t>(index);
    }
    std::stable_sort(plan.order.begin(), plan.order.end(),
                     [&](std::uint32_t lhs, std::uint32_t rhs) {
                         return table_index[lhs] < table_index[rhs];
                     });

    const auto frames_per_cta = static_cast<std::size_t>(block_size / 32) * (32u / lanes);
    std::size_t position = 0;
    while (position < plan.order.size()) {
        const std::uint32_t table = table_index[plan.order[position]];
        std::size_t group_end = position;
        while (group_end < plan.order.size() && table_index[plan.order[group_end]] == table) {
            ++group_end;
        }
        for (std::size_t base = position; base < group_end; base += frames_per_cta) {
            const auto count = static_cast<std::uint32_t>(
                std::min(frames_per_cta, group_end - base));
            plan.blocks.push_back(detail::RansBlockDesc{
                static_cast<std::uint32_t>(base), count, table, 0});
        }
        position = group_end;
    }
    return plan;
}

// Independent cached buffers inside a RansWorkspace. Decode and encode share
// the frequency and payload slots; the others are only used by one of them.
enum class DeviceSlot : std::size_t {
    kFrequency,
    kHeader,
    kBlocks,
    kDescriptors,
    kPayload,
    kOutput,
    kStatuses,
    kMagic,
    kSymbols,
    kStates,
    kLengths,
    kError,
    kCount,
};

enum class HostSlot : std::size_t {
    kStatuses,
    kStates,
    kLengths,
    kError,
    kCount,
};

// Records CUDA events around the phases of one call when enabled. Timing is
// diagnostic, so event failures only disable the measurement.
class StreamTimer {
public:
    StreamTimer(cudaStream_t stream, bool enabled) : stream_(stream), enabled_(enabled) {
        if (enabled_) {
            for (cudaEvent_t& event : events_) {
                if (cudaEventCreate(&event) != cudaSuccess) {
                    enabled_ = false;  // the already created events stay for the destructor
                    break;
                }
            }
        }
    }

    ~StreamTimer() {
        // Destroy whatever was created, even after a partial failure (enabled_
        // is false then but earlier events still exist).
        for (cudaEvent_t event : events_) {
            if (event != nullptr) {
                cudaEventDestroy(event);
            }
        }
    }

    StreamTimer(const StreamTimer&) = delete;
    StreamTimer& operator=(const StreamTimer&) = delete;

    void mark(int index) {
        if (enabled_) {
            cudaEventRecord(events_[index], stream_);
        }
    }

    [[nodiscard]] RansTimings elapsed() const {
        RansTimings result;
        if (!enabled_) {
            return result;
        }
        float h2d = 0.0F;
        float kernel = 0.0F;
        float d2h = 0.0F;
        cudaEventElapsedTime(&h2d, events_[0], events_[1]);
        cudaEventElapsedTime(&kernel, events_[1], events_[2]);
        cudaEventElapsedTime(&d2h, events_[2], events_[3]);
        result.h2d_ms = h2d;
        result.kernel_ms = kernel;
        result.d2h_ms = d2h;
        return result;
    }

private:
    cudaStream_t stream_ = nullptr;
    bool enabled_ = false;
    cudaEvent_t events_[4]{};
};

}  // namespace

struct RansWorkspace::Impl {
    struct DeviceEntry {
        DeviceBuffer buffer;
        std::size_t capacity = 0;
    };
    struct HostEntry {
        PinnedBuffer buffer;
        std::size_t capacity = 0;
    };
    std::array<DeviceEntry, static_cast<std::size_t>(DeviceSlot::kCount)> device;
    std::array<HostEntry, static_cast<std::size_t>(HostSlot::kCount)> host;
    int block_size = 256;
};

struct RansWorkspaceAccess {
    static void* device(RansWorkspace& workspace, DeviceSlot slot, std::size_t bytes,
                        core::ResourceError& error) {
        if (workspace.impl_ == nullptr) {
            error = core::ResourceError::kInvalidArgument;  // moved-from workspace
            return nullptr;
        }
        auto& entry = workspace.impl_->device[static_cast<std::size_t>(slot)];
        if (entry.capacity < bytes) {
            core::Result<DeviceBuffer, core::ResourceError> buffer = DeviceBuffer::allocate(bytes);
            if (!buffer) {
                error = buffer.error();
                return nullptr;
            }
            entry.buffer = std::move(buffer).value();
            entry.capacity = bytes;
        }
        error = core::ResourceError::kOk;
        return entry.buffer.data();
    }

    static void* host(RansWorkspace& workspace, HostSlot slot, std::size_t bytes,
                      core::ResourceError& error) {
        if (workspace.impl_ == nullptr) {
            error = core::ResourceError::kInvalidArgument;  // moved-from workspace
            return nullptr;
        }
        auto& entry = workspace.impl_->host[static_cast<std::size_t>(slot)];
        if (entry.capacity < bytes) {
            core::Result<PinnedBuffer, core::ResourceError> buffer = PinnedBuffer::allocate(bytes);
            if (!buffer) {
                error = buffer.error();
                return nullptr;
            }
            entry.buffer = std::move(buffer).value();
            entry.capacity = bytes;
        }
        error = core::ResourceError::kOk;
        return entry.buffer.data();
    }

    [[nodiscard]] static int block_size(const RansWorkspace& workspace) noexcept {
        return workspace.impl_ != nullptr ? workspace.impl_->block_size : 256;
    }
};

RansWorkspace::RansWorkspace() : impl_(std::make_unique<Impl>()) {}
RansWorkspace::~RansWorkspace() = default;
RansWorkspace::RansWorkspace(RansWorkspace&& other) noexcept = default;
RansWorkspace& RansWorkspace::operator=(RansWorkspace&& other) noexcept = default;

std::size_t RansWorkspace::cached_device_bytes() const noexcept {
    if (impl_ == nullptr) {
        return 0;
    }
    std::size_t total = 0;
    for (const Impl::DeviceEntry& entry : impl_->device) {
        total += entry.capacity;
    }
    return total;
}

std::size_t RansWorkspace::cached_host_bytes() const noexcept {
    if (impl_ == nullptr) {
        return 0;
    }
    std::size_t total = 0;
    for (const Impl::HostEntry& entry : impl_->host) {
        total += entry.capacity;
    }
    return total;
}

RansDeviceStaging RansWorkspace::cached_decode_staging() const noexcept {
    RansDeviceStaging staging;
    if (impl_ == nullptr) {
        return staging;
    }
    const auto capacity = [&](DeviceSlot slot) {
        return static_cast<std::uint64_t>(
            impl_->device[static_cast<std::size_t>(slot)].capacity);
    };
    staging.frequency_bytes = capacity(DeviceSlot::kFrequency);
    staging.header_bytes = capacity(DeviceSlot::kHeader);
    staging.block_bytes = capacity(DeviceSlot::kBlocks);
    staging.descriptor_bytes = capacity(DeviceSlot::kDescriptors);
    staging.payload_bytes = capacity(DeviceSlot::kPayload);
    staging.output_bytes = capacity(DeviceSlot::kOutput);
    staging.status_bytes = capacity(DeviceSlot::kStatuses);
    return staging;
}

std::uint64_t additional_device_bytes(const RansDeviceStaging& cached,
                                      const RansDeviceStaging& needed) noexcept {
    const auto extra = [](std::uint64_t need, std::uint64_t have) {
        return need > have ? need - have : 0;
    };
    return extra(needed.frequency_bytes, cached.frequency_bytes) +
           extra(needed.header_bytes, cached.header_bytes) +
           extra(needed.block_bytes, cached.block_bytes) +
           extra(needed.descriptor_bytes, cached.descriptor_bytes) +
           extra(needed.payload_bytes, cached.payload_bytes) +
           extra(needed.output_bytes, cached.output_bytes) +
           extra(needed.status_bytes, cached.status_bytes);
}

int RansWorkspace::block_size() const noexcept {
    return impl_ != nullptr ? impl_->block_size : 256;
}

bool RansWorkspace::set_block_size(int threads) {
    if (impl_ == nullptr || (threads != 128 && threads != 256 && threads != 512)) {
        return false;
    }
    impl_->block_size = threads;
    return true;
}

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
    RansWorkspace workspace;
    return rans_decode_frames(freq, 1, lanes, frames, output, stream, workspace, nullptr);
}

core::Result<RansDecodeStats, core::ResourceError> rans_decode_frames(
    const std::uint16_t freq[256],
    std::uint32_t lanes,
    std::span<const RansFrameView> frames,
    std::span<std::byte> output,
    Stream& stream,
    RansWorkspace& workspace,
    RansTimings* timings) {
    return rans_decode_frames(freq, 1, lanes, frames, output, stream, workspace, timings);
}

core::Result<RansDecodeStats, core::ResourceError> rans_decode_frames(
    const std::uint16_t* freq,
    std::uint32_t table_count,
    std::uint32_t lanes,
    std::span<const RansFrameView> frames,
    std::span<std::byte> output,
    Stream& stream) {
    RansWorkspace workspace;
    return rans_decode_frames(freq, table_count, lanes, frames, output, stream, workspace, nullptr);
}

core::Result<RansDecodeStats, core::ResourceError> rans_decode_frames(
    const std::uint16_t* freq,
    std::uint32_t table_count,
    std::uint32_t lanes,
    std::span<const RansFrameView> frames,
    std::span<std::byte> output,
    Stream& stream,
    RansWorkspace& workspace,
    RansTimings* timings) {
    // --- Validation --------------------------------------------------------
    if (freq == nullptr || table_count == 0 || lanes == 0 || lanes > kMaxLanes ||
        table_count > std::numeric_limits<std::uint32_t>::max() / 256u) {
        return core::ResourceError::kInvalidArgument;
    }
    for (std::uint32_t table = 0; table < table_count; ++table) {
        std::uint32_t freq_sum = 0;
        for (int symbol = 0; symbol < 256; ++symbol) {
            freq_sum += freq[table * 256u + static_cast<std::uint32_t>(symbol)];
        }
        if (freq_sum != kScale) {
            return core::ResourceError::kInvalidArgument;
        }
    }

    const std::size_t header_stride = 4 + 8 * static_cast<std::size_t>(lanes);
    if (frames.size() > std::numeric_limits<std::uint32_t>::max() ||
        output.size() > std::numeric_limits<std::uint32_t>::max()) {
        return core::ResourceError::kInvalidArgument;
    }

    std::uint64_t total_raw = 0;
    std::uint64_t total_payload = 0;
    // Views whose header raw_size disagrees with the descriptor: the CPU
    // decoder rejects those frames as corrupt, so they are reported through
    // the frame statuses instead of failing the whole call.
    std::vector<std::uint8_t> header_mismatch(frames.size(), 0);
    for (std::size_t index = 0; index < frames.size(); ++index) {
        const RansFrameView& frame = frames[index];
        if (frame.raw_size == 0 || frame.header.size() < header_stride ||
            frame.table_index >= table_count) {
            return core::ResourceError::kInvalidArgument;
        }
        if (load_u32_le(frame.header.data()) != frame.raw_size) {
            header_mismatch[index] = 1;  // descriptor and header disagree
        }
        std::uint64_t lane_total = 0;
        for (std::uint32_t lane = 0; lane < lanes; ++lane) {
            lane_total += load_u32_le(frame.header.data() + 4 + 4 * lanes + 4 * lane);
            // Same range check as the CPU decoder: states are in [1, 2^31).
            const std::uint32_t state = load_u32_le(frame.header.data() + 4 + 4 * lane);
            if (state == 0 || state >= kStateLimit) {
                return core::ResourceError::kInvalidArgument;
            }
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

    // --- Staging arenas (host) ---------------------------------------------
    std::vector<std::uint32_t> header_arena(header_bytes / 4, 0);
    std::vector<std::uint8_t> payload_arena(total_payload);
    std::vector<std::uint32_t> payload_offsets(frames.size());
    std::vector<std::uint32_t> table_indices(frames.size());
    std::uint32_t payload_offset = 0;
    for (std::size_t index = 0; index < frames.size(); ++index) {
        const RansFrameView& frame = frames[index];
        std::memcpy(header_arena.data() + index * header_stride / 4, frame.header.data(),
                    header_stride);
        if (!frame.payload.empty()) {
            std::memcpy(payload_arena.data() + payload_offset, frame.payload.data(),
                        frame.payload.size());
        }
        payload_offsets[index] = payload_offset;
        table_indices[index] = frame.table_index;
        payload_offset += static_cast<std::uint32_t>(frame.payload.size());
    }

    // Grouped by table for the CTA mapping; results map back via frame_index.
    const FramePlan plan =
        plan_frames(table_indices, lanes, RansWorkspaceAccess::block_size(workspace));
    std::vector<detail::RansFrameDesc> descriptors(frames.size());
    for (std::size_t position = 0; position < plan.order.size(); ++position) {
        const std::uint32_t original = plan.order[position];
        const RansFrameView& frame = frames[original];
        // A mismatched frame is not decoded (the CPU rejects it before its
        // decoder runs) and gets its corrupt status on the host below.
        descriptors[position] = detail::RansFrameDesc{
            static_cast<std::uint32_t>(static_cast<std::size_t>(original) * header_stride),
            payload_offsets[original],
            frame.out_offset,
            header_mismatch[original] != 0 ? 0u : frame.raw_size,
            original,
        };
    }

    // --- Workspace buffers -------------------------------------------------
    core::ResourceError error = core::ResourceError::kOk;
    const std::size_t table_bytes =
        static_cast<std::size_t>(table_count) * 256 * sizeof(std::uint16_t);
    void* const frequency_buffer =
        RansWorkspaceAccess::device(workspace, DeviceSlot::kFrequency, table_bytes, error);
    if (error != core::ResourceError::kOk) {
        return error;
    }
    void* const header_buffer =
        RansWorkspaceAccess::device(workspace, DeviceSlot::kHeader, header_bytes, error);
    if (error != core::ResourceError::kOk) {
        return error;
    }
    void* const block_buffer =
        RansWorkspaceAccess::device(workspace, DeviceSlot::kBlocks,
                                    plan.blocks.size() * sizeof(detail::RansBlockDesc), error);
    if (error != core::ResourceError::kOk) {
        return error;
    }
    void* const descriptor_buffer =
        RansWorkspaceAccess::device(workspace, DeviceSlot::kDescriptors,
                                    descriptors.size() * sizeof(detail::RansFrameDesc), error);
    if (error != core::ResourceError::kOk) {
        return error;
    }
    void* const payload_buffer =
        RansWorkspaceAccess::device(workspace, DeviceSlot::kPayload,
                                    total_payload > 0 ? total_payload : 1, error);
    if (error != core::ResourceError::kOk) {
        return error;
    }
    void* const output_buffer =
        RansWorkspaceAccess::device(workspace, DeviceSlot::kOutput, output.size(), error);
    if (error != core::ResourceError::kOk) {
        return error;
    }
    void* const status_buffer =
        RansWorkspaceAccess::device(workspace, DeviceSlot::kStatuses, frames.size(), error);
    if (error != core::ResourceError::kOk) {
        return error;
    }
    void* const status_host =
        RansWorkspaceAccess::host(workspace, HostSlot::kStatuses, frames.size(), error);
    if (error != core::ResourceError::kOk) {
        return error;
    }

    // --- Transfers, launch, read-back --------------------------------------
    StreamTimer timer(stream.handle(), timings != nullptr);
    // Best effort: wait for the queued work before returning an error, so no
    // buffer is reused or freed while the stream still references it.
    const auto drain = [&]() noexcept { cudaStreamSynchronize(stream.handle()); };
    timer.mark(0);
    const auto copy_up = [&](void* destination, const void* source, std::size_t bytes) {
        return copy_h2d_async(destination, source, bytes, stream.handle());
    };
    if (core::Result<void, core::ResourceError> status =
            copy_up(frequency_buffer, freq, table_bytes);
        !status) {
        drain();
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status =
            copy_up(header_buffer, header_arena.data(), header_bytes);
        !status) {
        drain();
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status =
            copy_up(block_buffer, plan.blocks.data(),
                    plan.blocks.size() * sizeof(detail::RansBlockDesc));
        !status) {
        drain();
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status =
            copy_up(descriptor_buffer, descriptors.data(),
                    descriptors.size() * sizeof(detail::RansFrameDesc));
        !status) {
        drain();
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status =
            copy_up(payload_buffer, payload_arena.data(), payload_arena.size());
        !status) {
        drain();
        return status.error();
    }
    timer.mark(1);

    detail::RansLaunchArgs args;
    args.freq = static_cast<const std::uint16_t*>(frequency_buffer);
    args.blocks = static_cast<const detail::RansBlockDesc*>(block_buffer);
    args.block_count = static_cast<std::uint32_t>(plan.blocks.size());
    args.lanes = lanes;
    args.frames = static_cast<const detail::RansFrameDesc*>(descriptor_buffer);
    args.header_arena = static_cast<const std::uint32_t*>(header_buffer);
    args.payload_arena = static_cast<const std::uint8_t*>(payload_buffer);
    args.output = static_cast<std::uint8_t*>(output_buffer);
    args.statuses = static_cast<std::uint8_t*>(status_buffer);
    args.stream = stream.handle();
    args.block_size = RansWorkspaceAccess::block_size(workspace);
    if (const cudaError_t status = detail::rans_decode_launch(args); status != cudaSuccess) {
        drain();
        return detail::to_resource_error(status);
    }
    timer.mark(2);

    if (core::Result<void, core::ResourceError> status =
            copy_d2h_async(status_buffer, status_host, frames.size(), stream.handle());
        !status) {
        drain();
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status =
            copy_d2h_async(output_buffer, output.data(), output.size(), stream.handle());
        !status) {
        drain();
        return status.error();
    }
    timer.mark(3);
    if (core::Result<void, core::ResourceError> status = stream.synchronize(); !status) {
        return status.error();  // the failing synchronise already drained the stream
    }
    if (timings != nullptr) {
        *timings = timer.elapsed();
    }

    // --- Status mapping ----------------------------------------------------
    RansDecodeStats stats;
    stats.frames = frames.size();
    stats.symbols = total_raw;
    auto* codes = static_cast<std::uint8_t*>(status_host);
    for (std::size_t index = 0; index < frames.size(); ++index) {
        if (header_mismatch[index] != 0) {
            codes[index] = 2;  // corrupt, as the CPU decoder reports it
        }
    }
    for (std::size_t index = 0; index < frames.size(); ++index) {
        if (codes[index] == 0) {
            stats.bytes_out += frames[index].raw_size;
            continue;
        }
        ++stats.failed_frames;
        // The lowest failed index, not the worst status: that is the order in
        // which the CPU decoder reports errors.
        if (stats.first_failed_frame == kNoFailedFrame) {
            stats.first_failed_frame = static_cast<std::uint32_t>(index);
            stats.first_failed_status =
                codes[index] == 1 ? RansStatus::kTruncated : RansStatus::kCorrupt;
        }
    }
    stats.status = stats.first_failed_status;
    return stats;
}

core::Result<RansEncodeStats, core::ResourceError> rans_encode_frames(
    const std::uint16_t freq[256],
    std::uint32_t lanes,
    std::span<const RansEncodeInput> frames,
    std::span<std::byte> payload_out,
    Stream& stream) {
    RansWorkspace workspace;
    return rans_encode_frames(freq, 1, lanes, frames, payload_out, stream, workspace, nullptr);
}

core::Result<RansEncodeStats, core::ResourceError> rans_encode_frames(
    const std::uint16_t freq[256],
    std::uint32_t lanes,
    std::span<const RansEncodeInput> frames,
    std::span<std::byte> payload_out,
    Stream& stream,
    RansWorkspace& workspace,
    RansTimings* timings) {
    return rans_encode_frames(freq, 1, lanes, frames, payload_out, stream, workspace, timings);
}

core::Result<RansEncodeStats, core::ResourceError> rans_encode_frames(
    const std::uint16_t* freq,
    std::uint32_t table_count,
    std::uint32_t lanes,
    std::span<const RansEncodeInput> frames,
    std::span<std::byte> payload_out,
    Stream& stream) {
    RansWorkspace workspace;
    return rans_encode_frames(freq, table_count, lanes, frames, payload_out, stream, workspace,
                              nullptr);
}

core::Result<RansEncodeStats, core::ResourceError> rans_encode_frames(
    const std::uint16_t* freq,
    std::uint32_t table_count,
    std::uint32_t lanes,
    std::span<const RansEncodeInput> frames,
    std::span<std::byte> payload_out,
    Stream& stream,
    RansWorkspace& workspace,
    RansTimings* timings) {
    // --- Validation --------------------------------------------------------
    if (freq == nullptr || table_count == 0 || lanes == 0 || lanes > kMaxLanes ||
        table_count > std::numeric_limits<std::uint32_t>::max() / 256u) {
        return core::ResourceError::kInvalidArgument;
    }
    for (std::uint32_t table = 0; table < table_count; ++table) {
        std::uint32_t freq_sum = 0;
        for (int symbol = 0; symbol < 256; ++symbol) {
            freq_sum += freq[table * 256u + static_cast<std::uint32_t>(symbol)];
        }
        if (freq_sum != kScale) {
            return core::ResourceError::kInvalidArgument;
        }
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
        if (frame.symbols.empty() || frame.table_index >= table_count) {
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
    std::vector<std::uint32_t> magic(static_cast<std::size_t>(table_count) * 256, 0);
    for (std::uint32_t table = 0; table < table_count; ++table) {
        for (std::size_t symbol = 0; symbol < 256; ++symbol) {
            const std::uint32_t f = freq[table * 256u + symbol];
            if (f > 1) {
                magic[table * 256u + symbol] = codec::rans::make_reciprocal(f).magic;
            }
        }
    }

    std::vector<std::uint8_t> symbol_arena(total_symbols);
    std::vector<std::uint32_t> symbol_offsets(frames.size());
    std::vector<std::uint32_t> table_indices(frames.size());
    std::uint32_t symbol_offset = 0;
    for (std::size_t index = 0; index < frames.size(); ++index) {
        const RansEncodeInput& frame = frames[index];
        std::memcpy(symbol_arena.data() + symbol_offset, frame.symbols.data(),
                    frame.symbols.size());
        symbol_offsets[index] = symbol_offset;
        table_indices[index] = frame.table_index;
        symbol_offset += static_cast<std::uint32_t>(frame.symbols.size());
    }

    // Grouped by table for the CTA mapping; results map back via frame_index.
    const FramePlan plan =
        plan_frames(table_indices, lanes, RansWorkspaceAccess::block_size(workspace));
    std::vector<detail::RansEncodeDesc> descriptors(frames.size());
    for (std::size_t position = 0; position < plan.order.size(); ++position) {
        const std::uint32_t original = plan.order[position];
        const RansEncodeInput& frame = frames[original];
        descriptors[position] = detail::RansEncodeDesc{
            symbol_offsets[original], frame.out_offset,
            static_cast<std::uint32_t>(frame.symbols.size()), original};
    }

    // --- Workspace buffers -------------------------------------------------
    const std::size_t lane_entries = frames.size() * lanes;
    const std::size_t lane_bytes = lane_entries * sizeof(std::uint32_t);

    core::ResourceError error = core::ResourceError::kOk;
    const std::size_t table_bytes =
        static_cast<std::size_t>(table_count) * 256 * sizeof(std::uint16_t);
    const std::size_t magic_bytes =
        static_cast<std::size_t>(table_count) * 256 * sizeof(std::uint32_t);
    void* const frequency_buffer =
        RansWorkspaceAccess::device(workspace, DeviceSlot::kFrequency, table_bytes, error);
    if (error != core::ResourceError::kOk) {
        return error;
    }
    void* const magic_buffer =
        RansWorkspaceAccess::device(workspace, DeviceSlot::kMagic, magic_bytes, error);
    if (error != core::ResourceError::kOk) {
        return error;
    }
    void* const symbol_buffer =
        RansWorkspaceAccess::device(workspace, DeviceSlot::kSymbols, total_symbols, error);
    if (error != core::ResourceError::kOk) {
        return error;
    }
    void* const block_buffer =
        RansWorkspaceAccess::device(workspace, DeviceSlot::kBlocks,
                                    plan.blocks.size() * sizeof(detail::RansBlockDesc), error);
    if (error != core::ResourceError::kOk) {
        return error;
    }
    void* const descriptor_buffer =
        RansWorkspaceAccess::device(workspace, DeviceSlot::kDescriptors,
                                    descriptors.size() * sizeof(detail::RansEncodeDesc), error);
    if (error != core::ResourceError::kOk) {
        return error;
    }
    void* const payload_buffer =
        RansWorkspaceAccess::device(workspace, DeviceSlot::kPayload, payload_out.size(), error);
    if (error != core::ResourceError::kOk) {
        return error;
    }
    void* const states_buffer =
        RansWorkspaceAccess::device(workspace, DeviceSlot::kStates, lane_bytes, error);
    if (error != core::ResourceError::kOk) {
        return error;
    }
    void* const lengths_buffer =
        RansWorkspaceAccess::device(workspace, DeviceSlot::kLengths, lane_bytes, error);
    if (error != core::ResourceError::kOk) {
        return error;
    }
    void* const error_buffer =
        RansWorkspaceAccess::device(workspace, DeviceSlot::kError, sizeof(std::uint32_t), error);
    if (error != core::ResourceError::kOk) {
        return error;
    }
    void* const states_host =
        RansWorkspaceAccess::host(workspace, HostSlot::kStates, lane_bytes, error);
    if (error != core::ResourceError::kOk) {
        return error;
    }
    void* const lengths_host =
        RansWorkspaceAccess::host(workspace, HostSlot::kLengths, lane_bytes, error);
    if (error != core::ResourceError::kOk) {
        return error;
    }
    void* const error_host =
        RansWorkspaceAccess::host(workspace, HostSlot::kError, sizeof(std::uint32_t), error);
    if (error != core::ResourceError::kOk) {
        return error;
    }

    // --- Transfers, launch, read-back --------------------------------------
    StreamTimer timer(stream.handle(), timings != nullptr);
    // Best effort: wait for the queued work before returning an error, so no
    // buffer is reused or freed while the stream still references it.
    const auto drain = [&]() noexcept { cudaStreamSynchronize(stream.handle()); };
    timer.mark(0);
    const auto copy_up = [&](void* destination, const void* source, std::size_t bytes) {
        return copy_h2d_async(destination, source, bytes, stream.handle());
    };
    const std::uint32_t zero = 0;
    if (core::Result<void, core::ResourceError> status =
            copy_up(frequency_buffer, freq, table_bytes);
        !status) {
        drain();
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status =
            copy_up(magic_buffer, magic.data(), magic_bytes);
        !status) {
        drain();
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status =
            copy_up(symbol_buffer, symbol_arena.data(), symbol_arena.size());
        !status) {
        drain();
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status =
            copy_up(block_buffer, plan.blocks.data(),
                    plan.blocks.size() * sizeof(detail::RansBlockDesc));
        !status) {
        drain();
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status =
            copy_up(descriptor_buffer, descriptors.data(),
                    descriptors.size() * sizeof(detail::RansEncodeDesc));
        !status) {
        drain();
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status =
            copy_up(error_buffer, &zero, sizeof(zero));
        !status) {
        drain();
        return status.error();
    }
    timer.mark(1);

    detail::RansEncodeLaunchArgs args;
    args.freq = static_cast<const std::uint16_t*>(frequency_buffer);
    args.magic = static_cast<const std::uint32_t*>(magic_buffer);
    args.lanes = lanes;
    args.blocks = static_cast<const detail::RansBlockDesc*>(block_buffer);
    args.block_count = static_cast<std::uint32_t>(plan.blocks.size());
    args.frames = static_cast<const detail::RansEncodeDesc*>(descriptor_buffer);
    args.symbols = static_cast<const std::uint8_t*>(symbol_buffer);
    args.payload = static_cast<std::uint8_t*>(payload_buffer);
    args.states = static_cast<std::uint32_t*>(states_buffer);
    args.lengths = static_cast<std::uint32_t*>(lengths_buffer);
    args.error = static_cast<std::uint32_t*>(error_buffer);
    args.stream = stream.handle();
    args.block_size = RansWorkspaceAccess::block_size(workspace);
    if (const cudaError_t status = detail::rans_encode_launch(args); status != cudaSuccess) {
        drain();
        return detail::to_resource_error(status);
    }
    timer.mark(2);

    if (core::Result<void, core::ResourceError> status =
            copy_d2h_async(states_buffer, states_host, lane_bytes, stream.handle());
        !status) {
        drain();
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status =
            copy_d2h_async(lengths_buffer, lengths_host, lane_bytes, stream.handle());
        !status) {
        drain();
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status =
            copy_d2h_async(error_buffer, error_host, sizeof(std::uint32_t), stream.handle());
        !status) {
        drain();
        return status.error();
    }
    if (core::Result<void, core::ResourceError> status = stream.synchronize(); !status) {
        drain();
        return status.error();
    }

    const std::uint32_t error_code = *static_cast<const std::uint32_t*>(error_host);
    if (error_code != 0) {
        // Bit 1 is a symbol with a zero frequency (invalid input); the other
        // bits mean the two kernel passes disagreed (a bug).
        return (error_code & 1u) != 0 ? core::ResourceError::kInvalidArgument
                                     : core::ResourceError::kDeviceError;
    }

    // Copy only the written regions back: the lengths are known now, and the
    // rest of the caller's slots is left untouched.
    const auto* lengths_ready = static_cast<const std::uint32_t*>(lengths_host);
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
                static_cast<const std::uint8_t*>(payload_buffer) + start,
                payload_out.data() + start, region_total, stream.handle());
            !status) {
            drain();
            return status.error();
        }
    }
    timer.mark(3);
    if (core::Result<void, core::ResourceError> status = stream.synchronize(); !status) {
        return status.error();  // the failing synchronise already drained the stream
    }
    if (timings != nullptr) {
        *timings = timer.elapsed();
    }

    // --- Header assembly and statistics -----------------------------------
    RansEncodeStats stats;
    stats.frames = frames.size();
    stats.symbols = total_symbols;
    const auto* states = static_cast<const std::uint32_t*>(states_host);
    for (std::size_t index = 0; index < frames.size(); ++index) {
        const RansEncodeInput& frame = frames[index];
        std::byte* header = payload_out.data() + frame.out_offset;
        store_u32_le(header, static_cast<std::uint32_t>(frame.symbols.size()));
        std::uint64_t region_total = 0;
        for (std::uint32_t lane = 0; lane < lanes; ++lane) {
            const std::size_t entry = index * lanes + lane;
            store_u32_le(header + 4 + 4 * lane, states[entry]);
            store_u32_le(header + 4 + 4 * lanes + 4 * lane, lengths_ready[entry]);
            region_total += lengths_ready[entry];
        }
        stats.bytes_out += header_stride + region_total;
    }
    return stats;
}

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
