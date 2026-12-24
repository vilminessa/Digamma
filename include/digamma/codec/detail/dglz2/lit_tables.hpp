#pragma once

// Shared helpers of the compact LIT model (order-1 contexts, lit_ctx_bits up
// to 8): prefix sums, the coarse search table, the slot -> symbol lookup and
// the deterministic table selection of the encoder.
//
// Used by the CPU codec and by the CUDA kernels (the device compiles the same
// code), so the low-level helpers carry DIGAMMA_LIT_FN - __host__ __device__
// under nvcc, plain inline for a C++ build.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#if defined(__CUDACC__)
#define DIGAMMA_LIT_FN __host__ __device__ inline
#else
#define DIGAMMA_LIT_FN inline
#endif

namespace digamma::codec::dglz2::detail {

inline constexpr std::uint32_t kLitSymbols = 256;
// Slot bucket of the coarse table: 1024 buckets of four slots each.
inline constexpr std::uint32_t kLitCoarseShift = 2;
inline constexpr std::uint32_t kLitCoarseBuckets = 1024;

// The two serialised table forms of the format (see src/codec/dglz2/tables.hpp).
inline constexpr std::size_t kLitBitmapBytes = kLitSymbols / 8;  // 32
inline constexpr std::size_t kLitDenseTableBytes = kLitSymbols * 2;  // 512

inline constexpr std::size_t kLitMaxContexts = 256;  // 2^8
inline constexpr std::size_t kLitPresenceBytes = kLitMaxContexts / 8;  // 32

// cum[s] = sum(freq[t] for t < s), 256 entries (no sentinel: a valid table
// sums to M, so the last symbol needs no bound check). Returns the total.
[[nodiscard]] DIGAMMA_LIT_FN std::uint32_t lit_build_cum(const std::uint16_t* freq,
                                                        std::uint16_t* cum) noexcept {
    std::uint32_t running = 0;
    for (std::uint32_t symbol = 0; symbol < kLitSymbols; ++symbol) {
        cum[symbol] = static_cast<std::uint16_t>(running);
        running += freq[symbol];
    }
    return running;
}

// coarse[b] = the largest symbol with cum[s] <= b * 4.
DIGAMMA_LIT_FN void lit_build_coarse(const std::uint16_t* cum,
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
[[nodiscard]] DIGAMMA_LIT_FN std::uint32_t lit_symbol(const std::uint16_t* coarse,
                                                     const std::uint16_t* cum,
                                                     std::uint32_t slot) noexcept {
    std::uint32_t symbol = coarse[slot >> kLitCoarseShift];
    while (symbol < kLitSymbols - 1 && cum[symbol + 1] <= slot) {
        ++symbol;
    }
    return symbol;
}

[[nodiscard]] DIGAMMA_LIT_FN std::uint32_t lit_present(const std::uint8_t* presence,
                                                      std::size_t context) noexcept {
    return (presence[context / 8] >> (context % 8)) & 1u;
}

[[nodiscard]] inline std::size_t lit_context_count(std::uint8_t ctx_bits) noexcept {
    return std::size_t{1} << ctx_bits;
}

[[nodiscard]] inline std::size_t lit_presence_size(std::uint8_t ctx_bits) noexcept {
    return (lit_context_count(ctx_bits) + 7) / 8;
}

// Visits every literal with its LIT context: the high ctx_bits bits of the
// previous literal, the chain restarting at every segment (the reference rule
// of docs/DGLZ2.md §6). Shared by the codec's presence scan and model builder
// and by the CPU entropy backend, so the three cannot drift apart.
template <typename Visit>
inline void for_each_lit_context(std::span<const std::byte> literals,
                                 std::span<const std::uint32_t> segment_sizes,
                                 std::uint8_t ctx_bits, Visit&& visit) {
    std::size_t offset = 0;
    for (const std::uint32_t raw : segment_sizes) {
        std::uint8_t previous = 0;
        for (std::uint32_t index = 0; index < raw; ++index) {
            const std::uint8_t value = std::to_integer<std::uint8_t>(literals[offset + index]);
            const std::uint8_t context =
                ctx_bits == 0 ? std::uint8_t{0}
                              : static_cast<std::uint8_t>(previous >> (8 - ctx_bits));
            visit(context, value);
            previous = value;
        }
        offset += raw;
    }
}

// Number of symbols with a non-zero count.
[[nodiscard]] inline std::size_t lit_symbols_present(
    const std::array<std::uint64_t, kLitSymbols>& histogram) noexcept {
    std::size_t count = 0;
    for (const std::uint64_t value : histogram) {
        if (value != 0) {
            ++count;
        }
    }
    return count;
}

// Entropy of one histogram, in bits (0 for an empty one).
[[nodiscard]] inline double lit_entropy_bits(
    const std::array<std::uint64_t, kLitSymbols>& histogram) noexcept {
    std::uint64_t total = 0;
    for (const std::uint64_t value : histogram) {
        total += value;
    }
    if (total == 0) {
        return 0.0;
    }
    double bits = 0.0;
    for (const std::uint64_t value : histogram) {
        if (value != 0) {
            bits += static_cast<double>(value) *
                    std::log2(static_cast<double>(total) / static_cast<double>(value));
        }
    }
    return bits;
}

// Canonical serialised cost of one table, in bytes: min(dense, sparse).
[[nodiscard]] inline std::size_t lit_table_cost(
    const std::array<std::uint64_t, kLitSymbols>& histogram) noexcept {
    return std::min(kLitDenseTableBytes, kLitBitmapBytes + 2 * lit_symbols_present(histogram));
}

// Selects the LIT tables of one block and returns their presence bitmap.
//
// ctx_bits <= 3 keeps the v2 rule: every context that holds a symbol gets a
// table (the decoder has no escape below order-1).
//
// ctx_bits >= 4 (order-1): context 0 is always kept because it is the escape
// target of the fallback (its histogram is the pooled one when it holds no
// symbol itself, so the escape table always exists). The other contexts are
// considered in decreasing symbol count (ties: smaller index); context c is
// kept when its saving over the current fallback exceeds its table cost:
//
//   saving_c = n_c * H(h_fallback) / n_fallback - H(h_c)      [bits]
//   cost_c   = 8 * (sparse_tables ? min(512, 32 + 2*K_c) : 512) [bits]
//
// and a kept context becomes the new fallback. Deterministic: only integer
// counts and the histogram order enter, the entropy is a plain double sum.
inline void lit_select_contexts(
    std::vector<std::array<std::uint64_t, kLitSymbols>>& histograms,
    std::vector<std::uint64_t>& totals, std::uint8_t ctx_bits, bool sparse_tables,
    std::array<std::uint8_t, kLitPresenceBytes>& presence) {
    presence.fill(0);
    const std::size_t context_count = lit_context_count(ctx_bits);
    if (ctx_bits <= 3) {
        for (std::size_t context = 0; context < context_count; ++context) {
            if (totals[context] != 0) {
                presence[context / 8] = static_cast<std::uint8_t>(
                    presence[context / 8] | (1u << (context % 8)));
            }
        }
        return;
    }

    // Context 0 is the escape target and carries the order-0 model: every
    // literal is pooled there, so a symbol that escapes from any context is
    // always encodable (and decodable) through it.
    std::array<std::uint64_t, kLitSymbols> pooled{};
    std::uint64_t pooled_total = 0;
    for (std::size_t context = 0; context < context_count; ++context) {
        if (totals[context] == 0) {
            continue;
        }
        for (std::size_t symbol = 0; symbol < kLitSymbols; ++symbol) {
            pooled[symbol] += histograms[context][symbol];
        }
        pooled_total += totals[context];
    }
    histograms[0] = pooled;
    totals[0] = pooled_total;
    presence[0] = 1;

    std::array<std::uint64_t, kLitSymbols> fallback = histograms[0];
    std::uint64_t fallback_total = totals[0];
    std::vector<std::uint32_t> order;
    order.reserve(context_count - 1);
    for (std::size_t context = 1; context < context_count; ++context) {
        if (totals[context] != 0) {
            order.push_back(static_cast<std::uint32_t>(context));
        }
    }
    std::sort(order.begin(), order.end(), [&totals](std::uint32_t left, std::uint32_t right) {
        if (totals[left] != totals[right]) {
            return totals[left] > totals[right];
        }
        return left < right;
    });

    for (const std::uint32_t context : order) {
        const double fallback_bits = lit_entropy_bits(fallback);
        const double context_bits = lit_entropy_bits(histograms[context]);
        const double saving =
            static_cast<double>(totals[context]) * fallback_bits /
                static_cast<double>(fallback_total) -
            context_bits;
        const double cost =
            8.0 * static_cast<double>(sparse_tables ? lit_table_cost(histograms[context])
                                                    : kLitDenseTableBytes);
        if (saving > cost) {
            presence[context / 8] = static_cast<std::uint8_t>(
                presence[context / 8] | (1u << (context % 8)));
            fallback = histograms[context];
            fallback_total = totals[context];
        }
    }
}

}  // namespace digamma::codec::dglz2::detail
