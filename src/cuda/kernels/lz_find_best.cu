// Parallel find_best for every position (M8 phase 2): one thread per position
// walks the hash chain exactly like the CPU MatchFinder::find_best. The chain
// comes from the parallel hash-chain construction (lz_match.cu).

#include <cstdint>

#include <cuda_runtime.h>

#include "lz_internal.hpp"

namespace digamma::cuda::detail {
namespace {

constexpr std::uint32_t kNil = 0xFFFFFFFFu;
constexpr std::uint32_t kMinMatchEnc = 4;
constexpr std::uint32_t kHashMul = 0x9E3779B1u;
constexpr int kThreads = 256;

__device__ inline std::uint32_t hash4(const std::uint8_t* data, std::uint32_t position,
                                      std::uint32_t hash4_bits) {
    std::uint32_t low = 0;
    for (int index = 0; index < 4; ++index) {
        low |= static_cast<std::uint32_t>(data[position + index]) << (8 * index);
    }
    return (low * kHashMul) >> (32 - hash4_bits);
}

__device__ inline std::uint32_t measure_match(const std::uint8_t* data, std::uint32_t candidate,
                                              std::uint32_t position, std::uint32_t max_length,
                                              std::uint32_t best_length) {
    // Exact early reject: a candidate only wins with a strictly longer
    // match, so comparing best_length + 1 bytes is enough. A mismatch
    // inside that prefix means length <= best_length (on equality the
    // nearer current best stays); a full prefix means strictly longer,
    // and only then is the rest measured.
    const std::uint32_t probe = min(max_length, best_length + 1);
    std::uint32_t length = 0;
    while (length < probe && data[candidate + length] == data[position + length]) {
        ++length;
    }
    if (length == probe && probe == best_length + 1 && probe < max_length) {
        while (length < max_length && data[candidate + length] == data[position + length]) {
            ++length;
        }
    }
    return length;
}

__global__ void find_best_kernel(const LzFindBest* __restrict__ blocks) {
    const LzFindBest block = blocks[blockIdx.x];
    const std::uint32_t stride = gridDim.x * blockDim.x;
    for (std::uint32_t position = blockIdx.x * blockDim.x + threadIdx.x;
         position < block.size; position += stride) {
        block.lengths[position] = 0;
        block.distances[position] = 0;
        if (static_cast<std::size_t>(position) + 5 > block.size) {
            continue;  // no full 5-byte hash
        }
        const std::uint32_t max_length = min(block.size - position, block.max_match);
        std::uint32_t best_length = kMinMatchEnc - 1;
        std::uint32_t best_distance = 0;

        // Probe the chainless 4-byte head first (same as CPU MatchFinder::find_best).
        if (block.prev4 != nullptr) {
            const std::uint32_t h4_candidate = block.prev4[position];
            if (h4_candidate != kNil && h4_candidate < position &&
                position - h4_candidate <= block.max_window) {
                const std::uint32_t length =
                    measure_match(block.data, h4_candidate, position, max_length, best_length);
                if (length > best_length) {
                    best_length = length;
                    best_distance = position - h4_candidate;
                }
            }
            if (best_distance != 0 &&
                (best_length >= block.nice_len || best_length >= max_length)) {
                block.lengths[position] = best_length;
                block.distances[position] = best_distance;
                continue;
            }
        }

        std::uint32_t depth = 0;
        // Same first candidate as the sequential find_best: after
        // insert_upto(position) the bucket head is the previous occurrence.
        std::uint32_t candidate = block.prev[position];
        while (candidate != kNil && depth < block.max_chain) {
            const std::uint32_t distance = position - candidate;
            if (distance > block.max_window) {
                break;  // older candidates are even farther
            }
            ++depth;
            const std::uint32_t length =
                measure_match(block.data, candidate, position, max_length, best_length);
            if (length > best_length) {
                best_length = length;
                best_distance = distance;
                if (length >= block.nice_len || length >= max_length) {
                    break;
                }
            }
            candidate = block.prev[candidate];
        }
        if (best_distance != 0) {
            block.lengths[position] = best_length;
            block.distances[position] = best_distance;
        }
    }
}

}  // namespace

cudaError_t lz_find_best_launch(const LzFindBestLaunchArgs& args) {
    if (args.block_count == 0) {
        return cudaSuccess;
    }
    find_best_kernel<<<args.block_count, kThreads, 0, args.stream>>>(args.blocks);
    return cudaGetLastError();
}

}  // namespace digamma::cuda::detail
