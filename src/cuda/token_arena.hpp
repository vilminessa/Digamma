#pragma once

// Token-arena policy shared by the GPU DGLZ2 parser paths (lz_parse_blocks and
// lz_decide_blocks).
//
// The worst case of one block is size + 2 tokens (every accepted match emits a
// literal-run token and a match token, at most two tokens per minimum match
// plus the trailing literal run). Allocating that worst case for every block
// made the peak VRAM proportional to it. Instead:
//  - each block starts with a modest guess (initial_token_capacity), and a
//    block whose kernel reported a token overflow is retried with its capacity
//    doubled, up to the worst case (grow_token_capacity). The kernels check
//    `capacity < 2 || capacity - count < 2` (and `< 1` for the trailing literal
//    run) before writing and are deterministic, so a retry writes the exact same
//    tokens as a single worst-case run;
//  - a batch is split into waves whose COMPLETE device staging (block data,
//    hash/chain/prev arrays, token arenas, counters and descriptors) fits
//    kWaveBudgetBytes. A single block whose staging alone is larger than the
//    budget still runs, alone in its wave.
//
// Callers validate the block size (<= UINT32_MAX - 2) before using these
// helpers, so capacity arithmetic never wraps a u32 and the byte math (done in
// size_t/u64) never wraps either.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "digamma/core/resources.hpp"
#include "lz_internal.hpp"

namespace digamma::cuda::detail {

// A small block still gets this many tokens, capped at size + 2.
inline constexpr std::uint32_t kMinTokenCapacity = 1024;

// Device-staging budget of one wave: data + hash/chain/prev + token arenas +
// counters + descriptors.
inline constexpr std::size_t kWaveBudgetBytes = std::size_t{64} << 20;

inline constexpr std::size_t kTokenArenaAlignment = 256;

[[nodiscard]] inline constexpr std::size_t token_arena_align(std::size_t value) noexcept {
    return (value + kTokenArenaAlignment - 1) & ~(kTokenArenaAlignment - 1);
}

[[nodiscard]] inline constexpr std::size_t token_arena_bytes(std::uint32_t capacity) noexcept {
    return token_arena_align(static_cast<std::size_t>(capacity) * sizeof(LzParseToken));
}

// Worst case: size + 2 tokens. Fits in u32 because callers validate the size.
[[nodiscard]] inline constexpr std::uint32_t max_token_capacity(std::size_t size) noexcept {
    return static_cast<std::uint32_t>(size + 2);
}

// Initial per-block guess: size / 4 + 16 tokens, clamped to
// [min(kMinTokenCapacity, size + 2), size + 2].
[[nodiscard]] inline constexpr std::uint32_t initial_token_capacity(std::size_t size) noexcept {
    const std::size_t maximum = size + 2;
    const std::size_t guess = size / 4 + 16;
    const std::size_t floor = std::min<std::size_t>(kMinTokenCapacity, maximum);
    return static_cast<std::uint32_t>(std::clamp(guess, floor, maximum));
}

// Next capacity after an overflow: double, capped at max_capacity. Returns
// `current` when the worst case is already reached.
[[nodiscard]] inline constexpr std::uint32_t grow_token_capacity(
    std::uint32_t current, std::uint32_t max_capacity) noexcept {
    if (current >= max_capacity) {
        return max_capacity;
    }
    const std::uint64_t doubled = static_cast<std::uint64_t>(current) * 2;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(doubled, max_capacity));
}

[[nodiscard]] inline constexpr bool token_arena_wave_fits(
    std::size_t used_bytes, std::size_t next_bytes,
    std::size_t budget = kWaveBudgetBytes) noexcept {
    return used_bytes <= budget && next_bytes <= budget - used_bytes;
}

// Conservative peak of one parse, used for the VRAM budget check. The stages
// do not overlap, so their peak - not the sum - bounds the call:
//  - match finder: build_match_finder stages data plus four u32 arrays per
//    position (hash, sorted, temp, prev) and three bucket arrays
//    (offsets, cursor, head): 17 * size + 12 * buckets; find_best_all stages
//    data plus three u32 arrays: 13 * size;
//  - decision: data + chain matches (8 bytes/pos, non-cost-aware only) or
//    prev (4 bytes/pos, cost-aware only) + the WORST-CASE token arena of
//    size + 2 tokens (20 * size bytes). The arena usually stays at the initial
//    guess (size / 4 + 16), but it may grow up to the worst case, and the
//    budget check must cover the real peak so it never admits a job that can
//    exceed the user's --gpu-max-memory.
// Plus a constant for the 256-byte region alignment and the descriptors.
[[nodiscard]] inline constexpr std::uint64_t parse_peak_estimate(
    std::size_t size, std::uint32_t hash_bits) noexcept {
    const std::uint64_t positions = size;
    const std::uint64_t buckets = std::uint64_t{1} << hash_bits;
    const std::uint64_t match_finder = 17 * positions + 12 * buckets;
    const std::uint64_t decision =
        13 * positions + token_arena_bytes(max_token_capacity(size));
    return std::max(match_finder, decision) + 65536;
}

// Peak token-arena and total device-buffer sizes observed since the last
// reset (diagnostics and tests; the parser paths record every wave arena).
struct TokenArenaStats {
    std::atomic<std::size_t> peak_token_bytes{0};
    std::atomic<std::size_t> peak_arena_bytes{0};
    std::atomic<std::uint64_t> allocations{0};
};

inline TokenArenaStats& token_arena_stats() {
    static TokenArenaStats stats;
    return stats;
}

inline void record_token_arena(std::size_t token_bytes, std::size_t arena_bytes) noexcept {
    TokenArenaStats& stats = token_arena_stats();
    std::size_t peak = stats.peak_token_bytes.load(std::memory_order_relaxed);
    while (token_bytes > peak &&
           !stats.peak_token_bytes.compare_exchange_weak(peak, token_bytes,
                                                         std::memory_order_relaxed)) {
    }
    peak = stats.peak_arena_bytes.load(std::memory_order_relaxed);
    while (arena_bytes > peak &&
           !stats.peak_arena_bytes.compare_exchange_weak(peak, arena_bytes,
                                                         std::memory_order_relaxed)) {
    }
    stats.allocations.fetch_add(1, std::memory_order_relaxed);
}

inline void reset_token_arena_stats() noexcept {
    TokenArenaStats& stats = token_arena_stats();
    stats.peak_token_bytes.store(0, std::memory_order_relaxed);
    stats.peak_arena_bytes.store(0, std::memory_order_relaxed);
    stats.allocations.store(0, std::memory_order_relaxed);
}

// Packs one wave from `pending`: greedily adds blocks while their staging
// bytes plus the wave overhead of the resulting block count fit `budget`.
// The first pending block is always taken, even when it alone exceeds the
// budget, so every pending block makes progress.
template <typename BlockBytes, typename WaveOverhead>
inline void select_token_arena_wave(const std::vector<std::size_t>& pending,
                                     BlockBytes block_bytes,
                                     WaveOverhead wave_overhead,
                                     std::size_t budget,
                                     std::vector<std::size_t>& wave,
                                     std::vector<std::size_t>& rest) {
    wave.clear();
    rest.clear();
    wave.reserve(pending.size());
    rest.reserve(pending.size());
    std::size_t used = 0;
    for (const std::size_t index : pending) {
        const std::size_t bytes = block_bytes(index);
        if (!wave.empty() &&
            (!token_arena_wave_fits(used, bytes, budget) ||
             wave_overhead(wave.size() + 1) > budget - used - bytes)) {
            rest.push_back(index);
            continue;
        }
        wave.push_back(index);
        used += bytes;
    }
}

// Runs `pending` waves through `run_wave`, retrying blocks that reported a
// token overflow with a doubled capacity until they fit or the worst case
// still overflows (kDeviceError). `block_bytes(index, capacity)` is the full
// staging cost of one block in a wave; `wave_overhead(count)` is the
// per-wave counters/descriptors cost; both are compared against `budget`.
template <typename BlockBytes, typename WaveOverhead, typename RunWave>
[[nodiscard]] inline core::ResourceError run_token_arena_waves(
    std::vector<std::uint32_t>& capacities,
    const std::vector<std::uint32_t>& max_capacities,
    std::vector<std::size_t> pending,
    BlockBytes block_bytes,
    WaveOverhead wave_overhead,
    RunWave run_wave,
    std::size_t budget = kWaveBudgetBytes) {
    std::vector<std::size_t> wave;
    std::vector<std::size_t> rest;
    std::vector<std::uint32_t> host_counts;
    std::vector<std::uint32_t> host_errors;
    while (!pending.empty()) {
        select_token_arena_wave(
            pending,
            [&](std::size_t index) { return block_bytes(index, capacities[index]); },
            wave_overhead, budget, wave, rest);
        const core::ResourceError error = run_wave(wave, host_counts, host_errors);
        if (error != core::ResourceError::kOk) {
            return error;
        }
        pending = std::move(rest);
        for (std::size_t local = 0; local < wave.size(); ++local) {
            const std::size_t index = wave[local];
            if (host_errors[local] != 0) {
                if (capacities[index] >= max_capacities[index]) {
                    // Even the worst-case arena overflowed: report as before.
                    return core::ResourceError::kDeviceError;
                }
                capacities[index] =
                    grow_token_capacity(capacities[index], max_capacities[index]);
                pending.push_back(index);
            } else if (host_counts[local] > capacities[index]) {
                return core::ResourceError::kDeviceError;
            }
        }
    }
    return core::ResourceError::kOk;
}

}  // namespace digamma::cuda::detail
