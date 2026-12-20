#pragma once

// CUDA device discovery. Only available in a CUDA build
// (DIGAMMA_WITH_CUDA=ON); the sources are compiled only then.

#include <cstdint>
#include <string>
#include <vector>

#include "digamma/config.hpp"

#if DIGAMMA_HAS_CUDA

#include "digamma/core/resources.hpp"

namespace digamma::cuda {

// One CUDA device as reported by the runtime. Indices are logical: they
// already honour CUDA_VISIBLE_DEVICES (the runtime remaps the visible set to
// 0..count-1). An `index` of -1 is the CPU pseudo-device produced by
// select_device() when the GPU is explicitly disabled or unavailable.
struct DeviceInfo {
    int index = -1;
    std::string name;
    std::uint64_t total_memory_bytes = 0;
    std::uint64_t free_memory_bytes = 0;
    int sm_count = 0;
    int max_threads_per_sm = 0;
    int compute_major = 0;
    int compute_minor = 0;
    int driver_version = 0;   // cudaDriverGetVersion bits (e.g. 12090)
    int runtime_version = 0;  // cudaRuntimeGetVersion bits (e.g. 12090)

    [[nodiscard]] bool is_cpu() const noexcept { return index < 0; }
};

// Fills `out` with every device the runtime can see. Returns kOk with an
// empty vector when no GPU exists, kNotAvailable when the driver is missing,
// kDeviceError for other runtime failures. Free memory needs a context, so
// the call briefly switches the current device (and restores it); a failed
// memory query leaves free_memory_bytes at 0 instead of failing the whole
// enumeration.
[[nodiscard]] core::ResourceError enumerate_devices(std::vector<DeviceInfo>& out);

// Picks the device for a limit set:
//  * device == -1                      -> CPU pseudo-device (index -1), kOk;
//  * device_uuid                       -> kUnsupported (reserved selector);
//  * device == N                      -> that logical index, kNotAvailable if
//                                        the index does not exist;
//  * device unset                      -> the device with the most free memory;
//  * no GPU visible                   -> CPU when allow_cpu_fallback is set,
//                                        otherwise kNotAvailable.
// A successful call with out.index == -1 means "run on the CPU".
[[nodiscard]] core::ResourceError select_device(const core::ResourceLimits& limits, DeviceInfo& out);

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
