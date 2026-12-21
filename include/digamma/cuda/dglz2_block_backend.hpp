#pragma once

// CUDA implementation of the DGLZ2 block backend seam
// (digamma/codec/dglz2/backend.hpp): the whole block - entropy decode and LZ
// token reconstruction - runs on the GPU and the final bytes are copied once
// into the caller's span. Only available in a CUDA build.

#include <cstdint>
#include <memory>

#include "digamma/config.hpp"

#if DIGAMMA_HAS_CUDA

#include "digamma/codec/dglz2/backend.hpp"
#include "digamma/cuda/rans_backend.hpp"  // kUnlimitedVramBytes

namespace digamma::cuda {

// vram_budget_bytes: 0 means no VRAM is available (the backend declines and
// the codec uses the CPU), kUnlimitedVramBytes means no limit. device_index < 0
// keeps the current device.
[[nodiscard]] std::unique_ptr<codec::dglz2::BlockBackend> make_cuda_block_backend(
    std::uint64_t vram_budget_bytes = kUnlimitedVramBytes, int device_index = -1);

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
