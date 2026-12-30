// Parallel DGLZ2 hash-chain construction (M8 phase 2), exactly equivalent to
// the sequential insert_upto loop:
//   hash every position, histogram by bucket, exclusive prefix sum, atomic
//   scatter into the buckets, sort every bucket by position, then prev[p] is
//   the predecessor of p inside its bucket (head[b] is the last one).
// The atomic scatter assigns the slots of a bucket in an arbitrary order; the
// per-bucket sort restores the strict increasing position order of the
// sequential insert, which is what makes prev exact.

#include <cstdint>

#include <cuda_runtime.h>

#include "lz_internal.hpp"

namespace digamma::cuda::detail {
namespace {

constexpr std::uint32_t kNil = 0xFFFFFFFFu;
constexpr int kThreads = 256;
constexpr int kScanThreads = 1024;

__device__ std::uint32_t hash5(const std::uint8_t* data, std::uint32_t position,
                              std::uint32_t hash_bits) {
    std::uint32_t low = 0;
    for (int index = 0; index < 4; ++index) {
        low |= static_cast<std::uint32_t>(data[position + index]) << (8 * index);
    }
    const std::uint32_t high = data[position + 4];
    const std::uint32_t mixed = (low * 0x9E3779B1u) ^ (high * 0x85EBCA77u);
    return mixed >> (32 - hash_bits);
}

__device__ inline void atomic_max_u32(std::uint32_t* address, std::uint32_t value) {
    std::uint32_t old = *address;
    for (;;) {
        if (old != kNil && old >= value) {
            return;
        }
        const std::uint32_t assumed = old;
        old = atomicCAS(address, assumed, value);
        if (old == assumed) {
            return;
        }
    }
}

// hash4[p] for every position, kNil where the 4-byte hash does not fit.
__global__ void hash4_kernel(const LzHashChain* __restrict__ blocks) {
    const LzHashChain block = blocks[blockIdx.x];
    const std::uint32_t stride = gridDim.x * blockDim.x;
    for (std::uint32_t position = blockIdx.x * blockDim.x + threadIdx.x;
         position < block.size; position += stride) {
        if (static_cast<std::size_t>(position) + 4 > block.size) {
            block.hash[position] = kNil;
            continue;
        }
        std::uint32_t low = 0;
        for (int index = 0; index < 4; ++index) {
            low |= static_cast<std::uint32_t>(block.data[position + index]) << (8 * index);
        }
        block.hash[position] = (low * 0x9E3779B1u) >> (32 - block.hash_bits);
    }
}

// Clear histogram offsets for a (possibly smaller) bucket count.
__global__ void clear_offsets_kernel(const LzHashChain* __restrict__ blocks) {
    const LzHashChain block = blocks[blockIdx.x];
    const std::uint32_t buckets = 1u << block.hash_bits;
    const std::uint32_t stride = gridDim.x * blockDim.x;
    for (std::uint32_t bucket = blockIdx.x * blockDim.x + threadIdx.x; bucket < buckets;
         bucket += stride) {
        block.offsets[bucket] = 0;
    }
}

// hash[p] for every position, kNil where the 5-byte hash does not fit.
__global__ void hash_kernel(const LzHashChain* __restrict__ blocks) {
    const LzHashChain block = blocks[blockIdx.x];
    const std::uint32_t stride = gridDim.x * blockDim.x;
    for (std::uint32_t position = blockIdx.x * blockDim.x + threadIdx.x;
         position < block.size; position += stride) {
        block.hash[position] =
            static_cast<std::size_t>(position) + 5 > block.size
                ? kNil
                : hash5(block.data, position, block.hash_bits);
    }
}

// Histogram into offsets[bucket] (order independent integer adds).
__global__ void histogram_kernel(const LzHashChain* __restrict__ blocks) {
    const LzHashChain block = blocks[blockIdx.x];
    const std::uint32_t stride = gridDim.x * blockDim.x;
    for (std::uint32_t position = blockIdx.x * blockDim.x + threadIdx.x;
         position < block.size; position += stride) {
        const std::uint32_t hash = block.hash[position];
        if (hash != kNil) {
            atomicAdd(&block.offsets[hash], 1u);
        }
    }
}

// In-place exclusive prefix sum over the buckets (one CTA).
__global__ void scan_kernel(const LzHashChain* __restrict__ blocks) {
    const LzHashChain block = blocks[blockIdx.x];
    const std::uint32_t buckets = 1u << block.hash_bits;
    __shared__ std::uint32_t sums[kScanThreads];
    // Balanced partition: with a ceil chunk the last threads would overlap.
    const std::uint32_t begin = static_cast<std::uint32_t>(
        static_cast<std::uint64_t>(threadIdx.x) * buckets / kScanThreads);
    const std::uint32_t end = static_cast<std::uint32_t>(
        static_cast<std::uint64_t>(threadIdx.x + 1) * buckets / kScanThreads);

    std::uint32_t local = 0;
    for (std::uint32_t bucket = begin; bucket < end; ++bucket) {
        local += block.offsets[bucket];
    }
    sums[threadIdx.x] = local;
    __syncthreads();
    for (std::uint32_t delta = 1; delta < kScanThreads; delta <<= 1) {
        const std::uint32_t value =
            threadIdx.x >= delta ? sums[threadIdx.x - delta] : 0u;
        __syncthreads();
        if (threadIdx.x >= delta) {
            sums[threadIdx.x] += value;
        }
        __syncthreads();
    }
    std::uint32_t running = threadIdx.x == 0 ? 0u : sums[threadIdx.x - 1];
    for (std::uint32_t bucket = begin; bucket < end; ++bucket) {
        const std::uint32_t count = block.offsets[bucket];
        block.offsets[bucket] = running;
        block.cursor[bucket] = running;  // consumed by the scatter
        running += count;
    }
    if (threadIdx.x == kScanThreads - 1) {
        block.offsets[buckets] = running;  // total number of linked positions
    }
}

// Atomic scatter: each position takes the next free slot of its bucket.
__global__ void scatter_kernel(const LzHashChain* __restrict__ blocks) {
    const LzHashChain block = blocks[blockIdx.x];
    const std::uint32_t stride = gridDim.x * blockDim.x;
    for (std::uint32_t position = blockIdx.x * blockDim.x + threadIdx.x;
         position < block.size; position += stride) {
        const std::uint32_t hash = block.hash[position];
        if (hash != kNil) {
            const std::uint32_t slot = atomicAdd(&block.cursor[hash], 1u);
            block.sorted[slot] = position;
        }
    }
}

// One thread per bucket: sort the bucket list by position. Small buckets use
// an insertion sort, large ones a 4-pass LSD radix sort (positions are u32 and
// the temp region of the bucket is disjoint from every other bucket's).
__global__ void sort_kernel(const LzHashChain* __restrict__ blocks) {
    const LzHashChain block = blocks[blockIdx.x];
    const std::uint32_t buckets = 1u << block.hash_bits;
    for (std::uint32_t bucket = threadIdx.x; bucket < buckets; bucket += blockDim.x) {
        const std::uint32_t begin = block.offsets[bucket];
        const std::uint32_t count = block.offsets[bucket + 1] - begin;
        if (count < 2) {
            continue;
        }
        std::uint32_t* const list = block.sorted + begin;
        if (count <= 64) {
            for (std::uint32_t index = 1; index < count; ++index) {
                const std::uint32_t value = list[index];
                std::uint32_t slot = index;
                while (slot > 0 && list[slot - 1] > value) {
                    list[slot] = list[slot - 1];
                    --slot;
                }
                list[slot] = value;
            }
            continue;
        }
        std::uint32_t* source = list;
        std::uint32_t* destination = block.temp + begin;
        for (int pass = 0; pass < 4; ++pass) {
            std::uint32_t histogram[256] = {};
            for (std::uint32_t index = 0; index < count; ++index) {
                ++histogram[(source[index] >> (8 * pass)) & 255u];
            }
            std::uint32_t running = 0;
            for (int symbol = 0; symbol < 256; ++symbol) {
                const std::uint32_t value = histogram[symbol];
                histogram[symbol] = running;
                running += value;
            }
            for (std::uint32_t index = 0; index < count; ++index) {
                const std::uint32_t value = source[index];
                destination[histogram[(value >> (8 * pass)) & 255u]++] = value;
            }
            std::uint32_t* const swap = source;
            source = destination;
            destination = swap;
        }
        // Four passes leave the result back in `list`.
    }
}

// head[bucket] = last (largest) position of the bucket.
__global__ void head_kernel(const LzHashChain* __restrict__ blocks) {
    const LzHashChain block = blocks[blockIdx.x];
    const std::uint32_t buckets = 1u << block.hash_bits;
    for (std::uint32_t bucket = threadIdx.x; bucket < buckets; bucket += blockDim.x) {
        const std::uint32_t begin = block.offsets[bucket];
        const std::uint32_t end = block.offsets[bucket + 1];
        block.head[bucket] = begin == end ? kNil : block.sorted[end - 1];
    }
}

// prev[p] = the position before p in its bucket (kNil for the first one). Only
// the linked positions live in `sorted`; the rest keep the kNil the host
// filled in.
__global__ void prev_kernel(const LzHashChain* __restrict__ blocks) {
    const LzHashChain block = blocks[blockIdx.x];
    const std::uint32_t linked = block.offsets[1u << block.hash_bits];
    const std::uint32_t stride = gridDim.x * blockDim.x;
    for (std::uint32_t slot = blockIdx.x * blockDim.x + threadIdx.x; slot < linked;
         slot += stride) {
        const std::uint32_t position = block.sorted[slot];
        const bool first = slot == 0 || block.hash[block.sorted[slot - 1]] != block.hash[position];
        block.prev[position] = first ? kNil : block.sorted[slot - 1];
    }
}

}  // namespace

cudaError_t lz_hash_chain_launch(const LzHashChainLaunchArgs& args) {
    if (args.block_count == 0) {
        return cudaSuccess;
    }
    const dim3 grid(args.block_count);
    const dim3 threads(kThreads);
    hash_kernel<<<grid, threads, 0, args.stream>>>(args.blocks);
    histogram_kernel<<<grid, threads, 0, args.stream>>>(args.blocks);
    scan_kernel<<<grid, kScanThreads, 0, args.stream>>>(args.blocks);
    scatter_kernel<<<grid, threads, 0, args.stream>>>(args.blocks);
    sort_kernel<<<grid, threads, 0, args.stream>>>(args.blocks);
    head_kernel<<<grid, threads, 0, args.stream>>>(args.blocks);
    prev_kernel<<<grid, threads, 0, args.stream>>>(args.blocks);
    return cudaGetLastError();
}

cudaError_t lz_hash_chain4_launch(const LzHashChainLaunchArgs& args) {
    if (args.block_count == 0) {
        return cudaSuccess;
    }
    const dim3 grid(args.block_count);
    const dim3 threads(kThreads);
    hash4_kernel<<<grid, threads, 0, args.stream>>>(args.blocks);
    clear_offsets_kernel<<<grid, threads, 0, args.stream>>>(args.blocks);
    histogram_kernel<<<grid, threads, 0, args.stream>>>(args.blocks);
    scan_kernel<<<grid, kScanThreads, 0, args.stream>>>(args.blocks);
    scatter_kernel<<<grid, threads, 0, args.stream>>>(args.blocks);
    sort_kernel<<<grid, threads, 0, args.stream>>>(args.blocks);
    prev_kernel<<<grid, threads, 0, args.stream>>>(args.blocks);
    return cudaGetLastError();
}

}  // namespace digamma::cuda::detail
