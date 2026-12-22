#pragma once

// CUDA implementation of the DGLZ2 entropy backend seam
// (digamma/codec/dglz2/backend.hpp): the plain rANS streams and the
// context-modelled LIT stream on the GPU. Only available in a CUDA build
// (DIGAMMA_WITH_CUDA=ON), so a CPU build never sees it.

#include <cstdint>
#include <memory>

#include "digamma/config.hpp"

#if DIGAMMA_HAS_CUDA

#include "digamma/codec/dglz2/backend.hpp"
#include "digamma/cuda/rans_backend.hpp"  // kUnlimitedVramBytes

namespace digamma::cuda {

// Creates the CUDA entropy backend. vram_budget_bytes follows
// CudaRansBackend: 0 means no VRAM is available (every job is declined),
// kUnlimitedVramBytes means no limit. device_index < 0 keeps the current
// device. The returned backend is the CPU-compatible reference: it produces
// the same bytes and statuses as make_cpu_entropy_backend().
[[nodiscard]] std::unique_ptr<codec::dglz2::Backend> make_cuda_entropy_backend(
    std::uint64_t vram_budget_bytes = kUnlimitedVramBytes, int device_index = -1);

// Creates the CUDA LZ parse backend (decision kernel). For the length-based
// parse and for the greedy cost-aware pass (CostMode::kAuto with
// search_all_reps) the result is the CPU parser's token sequence exactly. Jobs
// the kernel cannot reproduce - a cost_mode that disagrees with its mirror, the
// optimal DP - are declined, as is every job with a zero VRAM budget: the codec
// falls back to the CPU parser, so the payload never depends on the backend.
[[nodiscard]] std::unique_ptr<codec::dglz2::ParseBackend> make_cuda_parse_backend(
    std::uint64_t vram_budget_bytes = kUnlimitedVramBytes, int device_index = -1);

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
