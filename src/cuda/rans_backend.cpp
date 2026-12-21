// CUDA adapter for the DGLZ rANS backend seam.

#include "digamma/cuda/rans_backend.hpp"

#if DIGAMMA_HAS_CUDA

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include <cuda_runtime.h>

#include "cuda_error.hpp"
#include "digamma/codec/dglz/backend.hpp"
#include "digamma/codec/detail/lz/streams.hpp"
#include "digamma/codec/detail/rans/model.hpp"
#include "digamma/codec/detail/rans/serialize.hpp"
#include "digamma/codec/rans/codec.hpp"
#include "digamma/cuda/rans.hpp"

namespace digamma::cuda {
namespace {

using codec::dglz::RansBackendError;
using codec::dglz::RansBackendMetrics;
using codec::dglz::RansDecodeJob;
using codec::dglz::RansDecodeOutcome;
using codec::dglz::Status;

constexpr std::uint32_t kMaxLanes = 32;

[[nodiscard]] std::uint32_t load_u32_le(const std::byte* data) noexcept {
    std::uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
        value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(data[index]))
                 << (8 * index);
    }
    return value;
}

// The device has no separate "invalid" code; the CPU decoder's kInvalid maps
// to kCorrupt (a data error either way, never a reason to retry on the CPU).
[[nodiscard]] Status data_status(RansStatus status) noexcept {
    return status == RansStatus::kTruncated ? Status::kTruncated : Status::kCorrupt;
}

[[nodiscard]] std::uint64_t to_nanoseconds(double milliseconds) noexcept {
    return static_cast<std::uint64_t>(milliseconds * 1'000'000.0);
}

// Saves the current device, switches to `device` and restores it on exit.
class DeviceGuard {
public:
    explicit DeviceGuard(int device) : device_(device) {
        if (device_ < 0 || cudaGetDevice(&previous_) != cudaSuccess) {
            return;
        }
        if (previous_ == device_) {
            return;
        }
        active_ = cudaSetDevice(device_) == cudaSuccess;
    }

    ~DeviceGuard() {
        if (active_) {
            cudaSetDevice(previous_);
        }
    }

    DeviceGuard(const DeviceGuard&) = delete;
    DeviceGuard& operator=(const DeviceGuard&) = delete;

private:
    int device_ = -1;
    int previous_ = -1;
    bool active_ = false;
};

// Only a real allocation failure is an OOM; everything else (no device, bad
// driver, launch failure) is a device error.
[[nodiscard]] RansBackendError to_backend_error(core::ResourceError error) noexcept {
    return error == core::ResourceError::kOutOfMemory ? RansBackendError::kOutOfMemory
                                                      : RansBackendError::kDeviceError;
}

}  // namespace

struct CudaRansBackend::Impl {
    Impl(std::uint64_t budget, int index) : vram_budget(budget), device(index) {}

    RansWorkspace workspace;  // persistent device and pinned staging
    Stream stream;            // owned, created once
    std::uint64_t vram_budget = kUnlimitedVramBytes;
    int device = -1;
    RansBackendError init_error = RansBackendError::kOk;
    RansBackendMetrics metrics{};
};

CudaRansBackend::CudaRansBackend(std::uint64_t vram_budget_bytes, int device_index)
    : impl_(std::make_unique<Impl>(vram_budget_bytes, device_index)) {
    if (device_index < 0) {
        int current = 0;
        if (cudaGetDevice(&current) == cudaSuccess) {
            impl_->device = current;
        }
    }
    // The guard restores the caller's device on every exit path.
    const DeviceGuard guard(impl_->device);
    int active_device = -1;
    if (impl_->device >= 0 &&
        (cudaGetDevice(&active_device) != cudaSuccess || active_device != impl_->device)) {
        impl_->init_error = RansBackendError::kDeviceError;
        return;
    }

    // Initialise the primary context and the allocator before the first job.
    // Only a real allocation failure is an OOM; no device or a missing driver
    // is a device error (to_resource_error tells them apart).
    void* probe = nullptr;
    if (const cudaError_t status = cudaMalloc(&probe, 1); status != cudaSuccess) {
        impl_->init_error = to_backend_error(detail::to_resource_error(status));
        return;
    }
    cudaFree(probe);

    auto stream = Stream::create();
    if (!stream) {
        impl_->init_error = to_backend_error(stream.error());
        return;
    }
    impl_->stream = std::move(stream).value();

    // Warm the decode kernel up with a one-byte frame produced by the CPU
    // encoder, so the first real job does not pay the module load. A zero
    // budget means no VRAM is available: every job is declined, so there is
    // nothing worth warming up (and no allocation to spend on it).
    if (impl_->vram_budget == 0) {
        return;
    }
    codec::rans::FrequencyTable table{};
    table.freq.fill(16);
    codec::rans::build_cum(table.freq, table.cum);
    const std::array<std::byte, 1> symbols{std::byte{0}};
    codec::rans::EncoderOutput encoded;
    std::vector<std::byte> frame;
    if (codec::rans::encode(symbols, table, codec::rans::kDefaultParams, 1, encoded) !=
            codec::rans::Status::kOk ||
        codec::rans::write_frame(encoded, 1, frame) != codec::rans::Status::kOk) {
        impl_->init_error = RansBackendError::kDeviceError;
        return;
    }
    RansFrameView view;
    view.header = std::span<const std::byte>(frame.data(), 4 + 8 * 1);
    view.payload = std::span<const std::byte>(frame.data() + 12, frame.size() - 12);
    view.raw_size = 1;
    std::array<std::byte, 1> output{};
    const auto warm =
        rans_decode_frames(table.freq.data(), 1, std::span<const RansFrameView>(&view, 1), output,
                           impl_->stream, impl_->workspace);
    if (!warm) {
        impl_->init_error = to_backend_error(warm.error());
    }
}

CudaRansBackend::~CudaRansBackend() {
    // The workspace buffers and the stream belong to impl_->device: free them
    // with that device current, not with whatever device the thread switched to.
    const DeviceGuard guard(impl_ != nullptr ? impl_->device : -1);
    impl_.reset();
}

const char* CudaRansBackend::name() const noexcept {
    return "cuda";
}

RansDecodeOutcome CudaRansBackend::decode(const RansDecodeJob& job, std::span<std::byte> out) {
    ++impl_->metrics.calls;
    if (impl_->init_error != RansBackendError::kOk) {
        return {impl_->init_error, Status::kOk};
    }
    const DeviceGuard guard(impl_->device);
    if (job.lanes == 0 || job.lanes > kMaxLanes || job.tables.size() != codec::lz::kStreamCount ||
        out.size() != job.total_raw) {
        return {RansBackendError::kOk, Status::kInvalid};
    }

    // Host-side validation of every frame before any GPU work, so malformed
    // frames keep the CPU backend's data statuses instead of a backend error.
    const std::size_t header_size = 4 + 8 * static_cast<std::size_t>(job.lanes);
    std::uint64_t payload_bytes = 0;
    std::array<bool, codec::lz::kStreamCount> used{};
    for (const codec::dglz::RansFrameJob& item : job.frames) {
        if (item.stream >= codec::lz::kStreamCount) {
            return {RansBackendError::kOk, Status::kInvalid};
        }
        if (item.out_offset > out.size() || item.raw_size > out.size() - item.out_offset) {
            return {RansBackendError::kOk, Status::kInvalid};
        }
        if (item.frame.size() < header_size) {
            return {RansBackendError::kOk, Status::kTruncated};
        }
        const std::uint32_t header_raw = load_u32_le(item.frame.data());
        if (header_raw == 0) {
            return {RansBackendError::kOk, Status::kInvalid};
        }
        if (header_raw != item.raw_size) {
            return {RansBackendError::kOk, Status::kCorrupt};
        }
        std::uint64_t lane_total = 0;
        for (std::uint32_t lane = 0; lane < job.lanes; ++lane) {
            lane_total += load_u32_le(item.frame.data() + 4 + 4 * job.lanes + 4 * lane);
        }
        if (lane_total != item.frame.size() - header_size) {
            return {RansBackendError::kOk, Status::kInvalid};
        }
        used[item.stream] = true;
        payload_bytes += item.frame.size() - header_size;
    }

    // One table per stream. Streams without frames get a valid dummy table
    // because no frame references them.
    std::array<std::uint16_t, codec::lz::kStreamCount * 256> freq{};
    for (std::size_t stream = 0; stream < codec::lz::kStreamCount; ++stream) {
        if (used[stream]) {
            if (codec::rans::total(job.tables[stream].freq) != codec::rans::kScale) {
                return {RansBackendError::kOk, Status::kInvalid};
            }
            std::copy(job.tables[stream].freq.begin(), job.tables[stream].freq.end(),
                      freq.begin() + static_cast<std::ptrdiff_t>(stream * 256));
        } else {
            freq[stream * 256] = static_cast<std::uint16_t>(codec::rans::kScale);
        }
    }

    // Device footprint of this call before anything is copied: header arena,
    // frame and block descriptors, frequency tables, statuses, payload and
    // output. The workspace already keeps its buffers allocated, so only the
    // part beyond the cached capacity of each slot counts against the budget.
    //
    // The budget is a byte count, not a flag: 0 means no VRAM is available
    // (decline), and only kUnlimitedVramBytes disables the check.
    if (impl_->vram_budget != kUnlimitedVramBytes) {
        const std::uint64_t frame_count = job.frames.size();
        RansDeviceStaging needed;
        needed.frequency_bytes =
            static_cast<std::uint64_t>(codec::lz::kStreamCount) * 256u * sizeof(std::uint16_t);
        needed.header_bytes = frame_count * header_size;
        // Upper bounds: every CTA decodes at least one frame, so there are no
        // more block descriptors than frames (16 bytes each, 20 per frame).
        needed.block_bytes = frame_count * 16u;
        needed.descriptor_bytes = frame_count * 20u;
        // The decoder always reserves at least one payload byte.
        needed.payload_bytes = payload_bytes > 0 ? payload_bytes : 1;
        needed.output_bytes = out.size();
        needed.status_bytes = frame_count;
        const std::uint64_t additional = additional_device_bytes(
            impl_->workspace.cached_decode_staging(), needed);
        if (impl_->vram_budget == 0 || additional > impl_->vram_budget) {
            return {RansBackendError::kDeclined, Status::kOk};
        }
    }

    std::vector<RansFrameView> views;
    views.reserve(job.frames.size());
    for (const codec::dglz::RansFrameJob& item : job.frames) {
        RansFrameView view;
        view.header = item.frame.subspan(0, header_size);
        view.payload = item.frame.subspan(header_size);
        view.raw_size = item.raw_size;
        view.out_offset = item.out_offset;
        view.table_index = item.stream;
        views.push_back(view);
    }

    RansTimings timings;
    auto stats = rans_decode_frames(freq.data(),
                                    static_cast<std::uint32_t>(codec::lz::kStreamCount),
                                    job.lanes, views, out, impl_->stream, impl_->workspace,
                                    &timings);
    impl_->metrics.h2d_ns += to_nanoseconds(timings.h2d_ms);
    impl_->metrics.kernel_ns += to_nanoseconds(timings.kernel_ms);
    impl_->metrics.d2h_ns += to_nanoseconds(timings.d2h_ms);

    if (!stats) {
        switch (stats.error()) {
            case core::ResourceError::kOutOfMemory:
                return {RansBackendError::kOutOfMemory, Status::kOk};
            case core::ResourceError::kInvalidArgument:
                return {RansBackendError::kOk, Status::kInvalid};
            default:
                return {RansBackendError::kDeviceError, Status::kOk};
        }
    }
    if (stats.value().status != RansStatus::kOk) {
        // A broken payload: report the first failure and never let DGLZ retry
        // it on the CPU.
        return {RansBackendError::kOk, data_status(stats.value().first_failed_status)};
    }

    ++impl_->metrics.accelerated_calls;
    impl_->metrics.frames += job.frames.size();
    impl_->metrics.raw_bytes += job.total_raw;
    return {RansBackendError::kOk, Status::kOk};
}

RansBackendMetrics CudaRansBackend::take_metrics() noexcept {
    const RansBackendMetrics result = impl_->metrics;
    impl_->metrics = RansBackendMetrics{};
    return result;
}

std::unique_ptr<codec::dglz::RansBackend> make_cuda_rans_backend(
    std::uint64_t vram_budget_bytes, int device_index) {
    return std::make_unique<CudaRansBackend>(vram_budget_bytes, device_index);
}

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
