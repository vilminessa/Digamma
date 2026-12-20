#pragma once

// Internal CUDA helpers shared by the src/cuda translation units.

#include <cstddef>

#include <cuda_runtime.h>

namespace digamma::cuda::detail {

// cudaMemGetInfo only queries the current device, so switch to `index`
// temporarily and restore the previous device afterwards. Returns the raw
// runtime status; on failure the output parameters are left untouched.
inline cudaError_t query_device_memory(int index, std::size_t& free_bytes, std::size_t& total_bytes) {
    int current = 0;
    if (const cudaError_t status = cudaGetDevice(&current); status != cudaSuccess) {
        return status;
    }
    if (current != index) {
        if (const cudaError_t status = cudaSetDevice(index); status != cudaSuccess) {
            return status;
        }
    }
    std::size_t free_now = 0;
    std::size_t total_now = 0;
    const cudaError_t status = cudaMemGetInfo(&free_now, &total_now);
    if (current != index) {
        cudaSetDevice(current);  // best effort: the query result matters more
    }
    if (status == cudaSuccess) {
        free_bytes = free_now;
        total_bytes = total_now;
    }
    return status;
}

}  // namespace digamma::cuda::detail
