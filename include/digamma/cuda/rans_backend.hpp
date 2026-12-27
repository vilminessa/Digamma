#pragma once

// CUDA adapter for the DGLZ rANS backend seam
// (include/digamma/codec/dglz/backend.hpp). Only available in a CUDA build.

#include <cstdint>
#include <limits>
#include <memory>
#include <span>

#include "digamma/config.hpp"

#if DIGAMMA_HAS_CUDA

#include "digamma/codec/dglz/backend.hpp"

namespace digamma::cuda {

// Sentinel for "no VRAM limit" in the budget parameters below. A budget of 0
// is not "unlimited": it means no VRAM is available, so the backend declines
// every job that needs device memory.
inline constexpr std::uint64_t kUnlimitedVramBytes =
    std::numeric_limits<std::uint64_t>::max();

// Decodes the DGLZ rANS frames on the GPU through rans_decode_frames().
//
// Frames are grouped by stream (one CTA works with one frequency table), the
// output is written directly at each frame's out_offset, and the status of the
// first failed frame is reported as a data status - never as a backend error,
// so DGLZ does not retry a broken payload on the CPU. A job whose worst-case
// device footprint does not fit the VRAM budget is declined before any copy.
//
// Thread-safe: an internal mutex serializes the calls on a shared instance, so
// one instance may be shared by several threads (parallel extraction workers).
// Calls on one instance are serialized, so the effective parallelism of the
// GPU decodes does not grow with the number of threads sharing it. Every call
// switches to the instance's device and restores the caller's current device
// before it returns, so callers do not have to pin one themselves.
class CudaRansBackend final : public codec::dglz::RansBackend {
public:
    // vram_budget_bytes is the VRAM the backend may use: 0 means none is
    // available (jobs are declined before any copy), kUnlimitedVramBytes means
    // no limit. device_index < 0 keeps the current device. Initialises the
    // CUDA context, the stream and the kernel at construction.
    CudaRansBackend(std::uint64_t vram_budget_bytes, int device_index);
    ~CudaRansBackend() override;

    CudaRansBackend(const CudaRansBackend&) = delete;
    CudaRansBackend& operator=(const CudaRansBackend&) = delete;

    [[nodiscard]] const char* name() const noexcept override;

    [[nodiscard]] codec::dglz::RansDecodeOutcome decode(const codec::dglz::RansDecodeJob& job,
                                                       std::span<std::byte> out) override;

    [[nodiscard]] codec::dglz::RansBackendMetrics take_metrics() noexcept override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Creates the CUDA backend; see CudaRansBackend for the parameters.
[[nodiscard]] std::unique_ptr<codec::dglz::RansBackend> make_cuda_rans_backend(
    std::uint64_t vram_budget_bytes = kUnlimitedVramBytes, int device_index = -1);

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
