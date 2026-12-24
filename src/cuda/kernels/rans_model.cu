// GPU model building of a DGLZ2 block: the histograms of the eight token
// streams and of the LIT contexts, then the exact CPU normalize().
//
// The parser and the token-to-stream split stay on the CPU (see the M6 report);
// everything from the histograms to the rANS frames runs on the device.

#include <cstdint>

#include <cuda_runtime.h>

#include "rans_internal.hpp"

namespace digamma::cuda::detail {
namespace {

constexpr int kStreamCount = 8;
constexpr int kMaxContexts = 8;
constexpr int kSymbols = 256;
constexpr int kThreads = 256;

// --- Histograms -----------------------------------------------------------

__global__ void model_histogram_kernel(const RansModelLaunchArgs args) {
    // blockIdx.x < 8: histogram of that stream; otherwise one LIT segment.
    __shared__ std::uint32_t shared[kMaxContexts][kSymbols];
    const bool is_stream = blockIdx.x < kStreamCount;
    // The host declines ctx_bits > 3 for LIT work, but the shifts below must not
    // be undefined even if a caller slips through: clamp to the row count.
    const std::uint32_t ctx_bits = args.ctx_bits > 3 ? 3u : args.ctx_bits;
    const int context_count = is_stream ? 1 : (1 << ctx_bits);

    for (int entry = threadIdx.x; entry < context_count * kSymbols; entry += kThreads) {
        shared[entry >> 8][entry & 255] = 0;
    }
    __syncthreads();

    if (is_stream) {
        const std::uint32_t index = blockIdx.x;
        const std::uint8_t* const data = args.streams[index];
        const std::uint32_t size = args.stream_sizes[index];
        for (std::uint32_t position = threadIdx.x; position < size; position += kThreads) {
            atomicAdd(&shared[0][data[position]], 1u);
        }
        __syncthreads();
        for (int symbol = threadIdx.x; symbol < kSymbols; symbol += kThreads) {
            if (const std::uint32_t count = shared[0][symbol]; count != 0) {
                atomicAdd(&args.stream_histogram[index * kSymbols + symbol],
                          static_cast<unsigned long long>(count));
            }
        }
        return;
    }

    // LIT segment: the context chain restarts at its first literal.
    const std::uint32_t segment = blockIdx.x - kStreamCount;
    if (segment >= args.lit_segment_count) {
        return;
    }
    std::uint32_t base = 0;
    for (std::uint32_t previous = 0; previous < segment; ++previous) {
        base += args.lit_segments[previous];
    }
    const std::uint32_t size = args.lit_segments[segment];
    const std::uint8_t* const literals = args.streams[0];
    for (std::uint32_t position = threadIdx.x; position < size; position += kThreads) {
        const std::uint32_t symbol = literals[base + position];
        const std::uint32_t previous =
            position == 0 ? 0u : static_cast<std::uint32_t>(literals[base + position - 1]);
        const std::uint32_t context = previous >> (8 - ctx_bits);
        atomicAdd(&shared[context][symbol], 1u);
    }
    __syncthreads();
    for (int entry = threadIdx.x; entry < context_count * kSymbols; entry += kThreads) {
        const std::uint32_t count = shared[entry >> 8][entry & 255];
        if (count != 0) {
            atomicAdd(&args.context_histogram[entry], static_cast<unsigned long long>(count));
        }
    }
}

// --- Normalize (exact port of rans::normalize) ----------------------------

// Same integer algorithm as src/codec/rans/model.cpp: shortest path first, then
// remainder-ordered corrections. Returns false on an invalid table.
__device__ bool normalize_table(const unsigned long long* histogram,
                               unsigned long long total_samples, std::uint16_t* freq) {
    for (int symbol = 0; symbol < kSymbols; ++symbol) {
        freq[symbol] = 0;
    }
    if (total_samples == 0) {
        return false;
    }
    const std::uint32_t scale = 4096;

    std::uint16_t nonzero[kSymbols];
    int count = 0;
    for (int symbol = 0; symbol < kSymbols; ++symbol) {
        if (histogram[symbol] != 0) {
            nonzero[count++] = static_cast<std::uint16_t>(symbol);
        }
    }
    if (count == 0) {
        return false;
    }
    if (count == 1) {
        freq[nonzero[0]] = static_cast<std::uint16_t>(scale);
        return true;
    }

    std::int64_t remainder[kSymbols];
    std::int64_t sum = 0;
    for (int index = 0; index < count; ++index) {
        const int symbol = nonzero[index];
        const unsigned long long scaled = histogram[symbol] * scale;
        const unsigned long long quotient = scaled / total_samples;
        remainder[symbol] = static_cast<std::int64_t>(scaled % total_samples);
        const unsigned long long value = quotient == 0 ? 1 : quotient;
        freq[symbol] = static_cast<std::uint16_t>(value);
        sum += static_cast<std::int64_t>(value);
    }

    const std::int64_t target = static_cast<std::int64_t>(scale);
    while (sum < target) {
        // Same tie order as the CPU: largest remainder, then histogram count,
        // then the smallest symbol index (the scan keeps the first maximum).
        int best = nonzero[0];
        for (int index = 1; index < count; ++index) {
            const int symbol = nonzero[index];
            if (remainder[symbol] > remainder[best] ||
                (remainder[symbol] == remainder[best] &&
                 histogram[symbol] > histogram[best])) {
                best = symbol;
            }
        }
        ++freq[best];
        ++sum;
        remainder[best] -= static_cast<std::int64_t>(total_samples);
    }
    while (sum > target) {
        int best = -1;
        for (int index = 0; index < count; ++index) {
            const int symbol = nonzero[index];
            if (freq[symbol] <= 1) {
                continue;
            }
            if (best < 0 || freq[symbol] > freq[best] ||
                (freq[symbol] == freq[best] && histogram[symbol] > histogram[best])) {
                best = symbol;
            }
        }
        if (best < 0) {
            return false;
        }
        --freq[best];
        --sum;
    }
    return sum == target;
}

__global__ void model_normalize_kernel(const RansModelLaunchArgs args) {
    const int index = threadIdx.x;
    if (index < kStreamCount) {
        if (args.stream_sizes[index] == 0) {
            return;
        }
        if (!normalize_table(&args.stream_histogram[index * kSymbols], args.stream_sizes[index],
                             &args.stream_freq[index * kSymbols]) &&
            args.error != nullptr) {
            atomicOr(args.error, 1u);
        }
        return;
    }
    const int context = index - kStreamCount;
    // Clamped like the histogram kernel: the shift must stay defined even for
    // a ctx_bits the host did not decline.
    const std::uint32_t ctx_bits = args.ctx_bits > 3 ? 3u : args.ctx_bits;
    if (context >= (1 << ctx_bits)) {
        return;
    }
    unsigned long long total = 0;
    for (int symbol = 0; symbol < kSymbols; ++symbol) {
        total += args.context_histogram[context * kSymbols + symbol];
    }
    if (total == 0) {
        return;  // empty context: no table, the bit stays clear
    }
    if (!normalize_table(&args.context_histogram[context * kSymbols], total,
                         &args.context_freq[context * kSymbols]) &&
        args.error != nullptr) {
        atomicOr(args.error, 1u);
    }
}

}  // namespace

cudaError_t rans_model_histogram_launch(const RansModelLaunchArgs& args) {
    const std::uint32_t blocks = static_cast<std::uint32_t>(kStreamCount) + args.lit_segment_count;
    if (blocks == 0) {
        return cudaSuccess;
    }
    model_histogram_kernel<<<blocks, kThreads, 0, args.stream>>>(args);
    return cudaGetLastError();
}

cudaError_t rans_model_normalize_launch(const RansModelLaunchArgs& args) {
    // One thread per stream table and per LIT context (at most 16).
    model_normalize_kernel<<<1, kStreamCount + kMaxContexts, 0, args.stream>>>(args);
    return cudaGetLastError();
}

}  // namespace digamma::cuda::detail
