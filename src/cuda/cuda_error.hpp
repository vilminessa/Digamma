#pragma once

// Internal mapping from CUDA runtime statuses to the neutral resource error
// enum. No message strings cross the boundary: callers get a code only.

#include <cuda_runtime.h>

#include "digamma/core/resources.hpp"

namespace digamma::cuda::detail {

inline core::ResourceError to_resource_error(cudaError_t status) noexcept {
    switch (status) {
        case cudaSuccess:
            return core::ResourceError::kOk;
        case cudaErrorInvalidValue:
            return core::ResourceError::kInvalidArgument;
        case cudaErrorMemoryAllocation:
            return core::ResourceError::kOutOfMemory;
        case cudaErrorNoDevice:
        case cudaErrorInsufficientDriver:
        case cudaErrorDevicesUnavailable:
        case cudaErrorInvalidDevice:
            return core::ResourceError::kNotAvailable;
        case cudaErrorNotSupported:
            return core::ResourceError::kUnsupported;
        case cudaErrorNotPermitted:
            return core::ResourceError::kPermissionDenied;
        default:
            return core::ResourceError::kDeviceError;
    }
}

}  // namespace digamma::cuda::detail
