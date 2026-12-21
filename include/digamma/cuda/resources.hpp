#pragma once

// CUDA implementation of the neutral resource backend. Only available in a
// CUDA build (DIGAMMA_WITH_CUDA=ON).

#include <cstdint>
#include <memory>
#include <string>

#include "digamma/config.hpp"

#if DIGAMMA_HAS_CUDA

#include "digamma/core/resources.hpp"

namespace digamma::cuda {

// Returns the CUDA-backed resource backend. It never returns nullptr; on a
// machine without a GPU it behaves like the CPU backend (resolve falls back to
// the CPU pseudo-device when allow_cpu_fallback is set).
[[nodiscard]] std::unique_ptr<core::ResourceBackend> make_cuda_resource_backend();

// Resolves limits against explicit memory numbers instead of querying a
// device: the policy behind the CUDA backend's resolve(), exposed for tests.
// `device_index < 0` describes the CPU pseudo-device. When the selected GPU has
// no VRAM left after the driver reserve, an automatically selected device
// (`limits.device` unset) falls back to the CPU pseudo-device if
// `limits.allow_cpu_fallback` is set (the same rule select_device uses when no
// GPU is visible at all), while an explicitly requested GPU returns
// kOutOfMemory: zero is a real budget of zero bytes, never "unlimited".
[[nodiscard]] core::ResourceError resolve_resources(const core::ResourceLimits& limits,
                                                    std::uint64_t free_bytes,
                                                    std::uint64_t total_bytes,
                                                    int device_index,
                                                    const std::string& device_name,
                                                    core::ResourceSnapshot& out);

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
