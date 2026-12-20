#pragma once

// CUDA implementation of the neutral resource backend. Only available in a
// CUDA build (DIGAMMA_WITH_CUDA=ON).

#include <memory>

#include "digamma/config.hpp"

#if DIGAMMA_HAS_CUDA

#include "digamma/core/resources.hpp"

namespace digamma::cuda {

// Returns the CUDA-backed resource backend. It never returns nullptr; on a
// machine without a GPU it behaves like the CPU backend (resolve falls back to
// the CPU pseudo-device when allow_cpu_fallback is set).
[[nodiscard]] std::unique_ptr<core::ResourceBackend> make_cuda_resource_backend();

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
