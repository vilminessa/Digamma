#pragma once

// A tiny validating kernel: the infrastructure path h2d -> kernel -> d2h is
// only useful if a result can be checked against a CPU reference. The fold is
// a plain XOR of the little-endian 64-bit words of the input (the tail bytes
// are folded into the low lanes); it is NOT a hash suitable for integrity
// guarantees, only a deterministic value both sides can compute cheaply.

#include <cstddef>
#include <cstdint>

#include "digamma/config.hpp"

#if DIGAMMA_HAS_CUDA

#include <cuda_runtime.h>

#include "digamma/core/errors.hpp"
#include "digamma/core/resources.hpp"

namespace digamma::cuda {

// CPU reference, same fold as the kernel.
[[nodiscard]] std::uint64_t checksum_host(const void* data, std::size_t size) noexcept;

// Runs the kernel on the GPU over `data` (may be non-pinned host memory) and
// returns the checksum. The copy and the kernel are queued on `stream`
// (nullptr = default stream) and the call synchronizes before returning.
[[nodiscard]] core::Result<std::uint64_t, core::ResourceError> checksum_device(
    const void* data, std::size_t size, cudaStream_t stream = nullptr);

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
