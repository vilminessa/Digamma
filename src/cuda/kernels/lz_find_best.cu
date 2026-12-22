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
constexpr int kThreads = 256;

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
            // Exact early reject: a candidate only wins with a strictly longer
            // match, so comparing best_length + 1 bytes is enough. A mismatch
            // inside that prefix means length <= best_length (on equality the
            // nearer current best stays); a full prefix means strictly longer,
            // and only then is the rest measured.
            const std::uint32_t probe = min(max_length, best_length + 1);
            std::uint32_t length = 0;
            while (length < probe &&
                   block.data[candidate + length] == block.data[position + length]) {
                ++length;
            }
            if (length == probe && probe == best_length + 1 && probe < max_length) {
                while (length < max_length &&
                       block.data[candidate + length] == block.data[position + length]) {
                    ++length;
                }
            }
            if (length > best_length) {
                best_length = length;
                best_distance = distance;
                if (length >= block.nice_len) {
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
