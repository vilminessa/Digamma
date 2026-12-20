// Validating checksum kernel: proves the h2d -> kernel -> d2h path works by
// comparing against the CPU reference in checksum_host().

#include "digamma/cuda/checksum.hpp"

#if DIGAMMA_HAS_CUDA

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <utility>

#include <cuda_runtime.h>

#include "cuda_error.hpp"
#include "digamma/cuda/buffer.hpp"

namespace digamma::cuda {
namespace {

// XOR of all 64-bit words plus the tail bytes. Block reduce with shuffles;
// one 32-bit XOR is accumulated per block into the global result.
__global__ void xor_checksum_kernel(const unsigned char* data, unsigned long long size,
                                   unsigned long long* out) {
    const unsigned long long words = size / 8ull;
    const unsigned long long stride =
        static_cast<unsigned long long>(gridDim.x) * static_cast<unsigned long long>(blockDim.x);
    const unsigned long long index =
        static_cast<unsigned long long>(blockIdx.x) * static_cast<unsigned long long>(blockDim.x) +
        threadIdx.x;

    unsigned long long acc = 0;
    const auto* words_data = reinterpret_cast<const unsigned long long*>(data);
    for (unsigned long long i = index; i < words; i += stride) {
        acc ^= words_data[i];
    }
    const unsigned long long tail_start = words * 8ull;
    for (unsigned long long i = tail_start + index; i < size; i += stride) {
        acc ^= static_cast<unsigned long long>(data[i]) << ((i - tail_start) * 8ull);
    }

    // Warp-level XOR reduction, then one shared value per warp.
    for (int offset = 16; offset > 0; offset >>= 1) {
        acc ^= __shfl_xor_sync(0xffffffffu, acc, offset);
    }
    __shared__ unsigned long long warp_sums[32];
    const int lane = static_cast<int>(threadIdx.x) & 31;
    const int warp = static_cast<int>(threadIdx.x) >> 5;
    if (lane == 0) {
        warp_sums[warp] = acc;
    }
    __syncthreads();
    if (warp == 0) {
        const int warps = (static_cast<int>(blockDim.x) + 31) >> 5;
        acc = lane < warps ? warp_sums[lane] : 0ull;
        for (int offset = 16; offset > 0; offset >>= 1) {
            acc ^= __shfl_xor_sync(0xffffffffu, acc, offset);
        }
        if (lane == 0) {
            atomicXor(out, acc);
        }
    }
}

}  // namespace

std::uint64_t checksum_host(const void* data, std::size_t size) noexcept {
    const auto* bytes = static_cast<const unsigned char*>(data);
    std::uint64_t result = 0;
    std::size_t offset = 0;
    // Little-endian host assumption (x86-64): the kernel loads 64-bit words.
    for (; offset + 8 <= size; offset += 8) {
        std::uint64_t word = 0;
        std::memcpy(&word, bytes + offset, 8);
        result ^= word;
    }
    for (std::size_t i = offset; i < size; ++i) {
        result ^= static_cast<std::uint64_t>(bytes[i]) << ((i - offset) * 8);
    }
    return result;
}

core::Result<std::uint64_t, core::ResourceError> checksum_device(const void* data, std::size_t size,
                                                                cudaStream_t stream) {
    if (data == nullptr && size != 0) {
        return core::ResourceError::kInvalidArgument;
    }
    if (size == 0) {
        return std::uint64_t{0};
    }

    core::Result<DeviceBuffer, core::ResourceError> input = DeviceBuffer::allocate(size);
    if (!input) {
        return input.error();
    }
    core::Result<DeviceBuffer, core::ResourceError> output =
        DeviceBuffer::allocate(sizeof(std::uint64_t));
    if (!output) {
        return output.error();
    }
    DeviceBuffer device_input = std::move(input).value();
    DeviceBuffer device_output = std::move(output).value();

    if (core::Result<void, core::ResourceError> status =
            copy_h2d_async(device_input.data(), data, size, stream);
        !status) {
        return status.error();
    }
    if (const cudaError_t status =
            cudaMemsetAsync(device_output.data(), 0, sizeof(std::uint64_t), stream);
        status != cudaSuccess) {
        return detail::to_resource_error(status);
    }

    constexpr int threads = 256;
    const std::uint64_t words = (static_cast<std::uint64_t>(size) + 7) / 8;
    const auto blocks = static_cast<int>(
        std::min<std::uint64_t>(1024, std::max<std::uint64_t>(1, (words + threads - 1) / threads)));
    xor_checksum_kernel<<<blocks, threads, 0, stream>>>(
        static_cast<const unsigned char*>(device_input.data()),
        static_cast<unsigned long long>(size),
        static_cast<unsigned long long*>(device_output.data()));
    if (const cudaError_t status = cudaGetLastError(); status != cudaSuccess) {
        return detail::to_resource_error(status);
    }

    std::uint64_t result = 0;
    if (core::Result<void, core::ResourceError> status =
            copy_d2h_async(device_output.data(), &result, sizeof(result), stream);
        !status) {
        return status.error();
    }
    if (const cudaError_t status = cudaStreamSynchronize(stream); status != cudaSuccess) {
        return detail::to_resource_error(status);
    }
    return result;
}

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
