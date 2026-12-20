#include "digamma/cuda/device.hpp"

#if DIGAMMA_HAS_CUDA

#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

#include <cuda_runtime.h>

#include "cuda_error.hpp"
#include "cuda_util.hpp"

namespace digamma::cuda {

core::ResourceError enumerate_devices(std::vector<DeviceInfo>& out) {
    out.clear();

    int count = 0;
    if (const cudaError_t status = cudaGetDeviceCount(&count); status != cudaSuccess) {
        return detail::to_resource_error(status);
    }
    if (count <= 0) {
        return core::ResourceError::kOk;  // no accelerator: an empty list is valid
    }

    int driver_version = 0;
    int runtime_version = 0;
    cudaDriverGetVersion(&driver_version);
    cudaRuntimeGetVersion(&runtime_version);

    out.reserve(static_cast<std::size_t>(count));
    for (int index = 0; index < count; ++index) {
        cudaDeviceProp properties{};
        if (const cudaError_t status = cudaGetDeviceProperties(&properties, index);
            status != cudaSuccess) {
            out.clear();
            return detail::to_resource_error(status);
        }

        DeviceInfo device;
        device.index = index;
        device.name = properties.name;
        device.total_memory_bytes = static_cast<std::uint64_t>(properties.totalGlobalMem);
        device.sm_count = properties.multiProcessorCount;
        device.max_threads_per_sm = properties.maxThreadsPerMultiProcessor;
        device.compute_major = properties.major;
        device.compute_minor = properties.minor;
        device.driver_version = driver_version;
        device.runtime_version = runtime_version;

        std::size_t free_bytes = 0;
        std::size_t total_bytes = 0;
        if (detail::query_device_memory(index, free_bytes, total_bytes) == cudaSuccess) {
            device.free_memory_bytes = static_cast<std::uint64_t>(free_bytes);
            device.total_memory_bytes = static_cast<std::uint64_t>(total_bytes);
        }

        out.push_back(std::move(device));
    }
    return core::ResourceError::kOk;
}

core::ResourceError select_device(const core::ResourceLimits& limits, DeviceInfo& out) {
    out = DeviceInfo{};

    if (limits.device && *limits.device == -1) {
        return core::ResourceError::kOk;  // CPU was requested explicitly
    }
    if (limits.device_uuid) {
        return core::ResourceError::kUnsupported;  // reserved selector, not implemented yet
    }

    std::vector<DeviceInfo> devices;
    const core::ResourceError enumerate_error = enumerate_devices(devices);

    // An explicit GPU request never falls back silently: allow_cpu_fallback
    // only covers automatic selection (matching the CPU backend).
    if (limits.device) {
        if (enumerate_error != core::ResourceError::kOk) {
            return enumerate_error;
        }
        const int index = *limits.device;
        if (index < 0 || index >= static_cast<int>(devices.size())) {
            return core::ResourceError::kNotAvailable;
        }
        out = devices[static_cast<std::size_t>(index)];
        return core::ResourceError::kOk;
    }
    if (enumerate_error != core::ResourceError::kOk) {
        return limits.allow_cpu_fallback ? core::ResourceError::kOk : enumerate_error;
    }
    if (devices.empty()) {
        return limits.allow_cpu_fallback ? core::ResourceError::kOk
                                         : core::ResourceError::kNotAvailable;
    }

    out = *std::max_element(devices.begin(), devices.end(),
                            [](const DeviceInfo& lhs, const DeviceInfo& rhs) {
                                return lhs.free_memory_bytes < rhs.free_memory_bytes;
                            });
    return core::ResourceError::kOk;
}

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
