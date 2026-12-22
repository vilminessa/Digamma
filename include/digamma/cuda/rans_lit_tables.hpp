#pragma once

// Shared helpers of the compact LIT model: prefix sums, the coarse search
// table and the slot -> symbol lookup. Host and device, so the lookup can be
// unit-tested against upper_bound without a GPU.

#include <cstdint>

namespace digamma::cuda::detail {

inline constexpr std::uint32_t kLitSymbols = 256;
// Slot bucket of the coarse table: 1024 buckets of four slots each.
inline constexpr std::uint32_t kLitCoarseShift = 2;
inline constexpr std::uint32_t kLitCoarseBuckets = 1024;

// cum[s] = sum(freq[t] for t < s), 256 entries (no sentinel: a valid table
// sums to M, so the last symbol needs no bound check). Returns the total.
[[nodiscard]] __host__ __device__ inline std::uint32_t lit_build_cum(
    const std::uint16_t* freq, std::uint16_t* cum) noexcept {
    std::uint32_t running = 0;
    for (std::uint32_t symbol = 0; symbol < kLitSymbols; ++symbol) {
        cum[symbol] = static_cast<std::uint16_t>(running);
        running += freq[symbol];
    }
    return running;
}

// coarse[b] = the largest symbol with cum[s] <= b * 4.
__host__ __device__ inline void lit_build_coarse(const std::uint16_t* cum,
                                                std::uint16_t* coarse) noexcept {
    std::uint32_t symbol = 0;
    for (std::uint32_t bucket = 0; bucket < kLitCoarseBuckets; ++bucket) {
        const std::uint32_t target = bucket << kLitCoarseShift;
        while (symbol + 1 < kLitSymbols && cum[symbol + 1] <= target) {
            ++symbol;
        }
        coarse[bucket] = static_cast<std::uint16_t>(symbol);
    }
}

// Symbol of `slot`: the smallest s with cum[s] <= slot < cum[s + 1]. The coarse
// table lands at or before it, so only a forward refine is needed. Requires a
// table that sums to M = 4096 (then slot < M always finds a symbol).
[[nodiscard]] __host__ __device__ inline std::uint32_t lit_symbol(
    const std::uint16_t* coarse, const std::uint16_t* cum, std::uint32_t slot) noexcept {
    std::uint32_t symbol = coarse[slot >> kLitCoarseShift];
    while (symbol < kLitSymbols - 1 && cum[symbol + 1] <= slot) {
        ++symbol;
    }
    return symbol;
}

}  // namespace digamma::cuda::detail
