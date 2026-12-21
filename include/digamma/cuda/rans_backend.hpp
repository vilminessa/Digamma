#pragma once

// CUDA adapter for the DGLZ rANS backend seam
// (include/digamma/codec/dglz/backend.hpp). Only available in a CUDA build.

#include <cstdint>
#include <memory>
#include <span>

#include "digamma/config.hpp"

#if DIGAMMA_HAS_CUDA

#include "digamma/codec/dglz/backend.hpp"

namespace digamma::cuda {

// Decodes the DGLZ rANS frames on the GPU through rans_decode_frames().
//
// Frames are grouped by stream (one CTA works with one frequency table), the
// output is written directly at each frame's out_offset, and the status of the
// first failed frame is reported as a data status - never as a backend error,
// so DGLZ does not retry a broken payload on the CPU. A job whose worst-case
// device footprint does not fit the VRAM budget is declined before any copy.
//
// Not thread-safe: use one instance per thread and device. Every call switches
// to the instance's device and restores the caller's current device before it
// returns, so callers do not have to pin one themselves.
class CudaRansBackend final : public codec::dglz::RansBackend {
public:
    // vram_budget_bytes == 0 means "no budget"; device_index < 0 keeps the
    // current device. Initialises the CUDA context, the stream and the kernel
    // at construction.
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
    std::uint64_t vram_budget_bytes = 0, int device_index = -1);

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
