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
//    `count + N > capacity` before writing and are deterministic, so a retry
//    writes the exact same tokens as a single worst-case run;
//  - a batch is split into waves whose aligned token arenas sum to at most
//    kTokenArenaBudgetBytes. A single block whose arena alone is larger than
//    the budget still runs, alone in its wave.
//
// Callers validate the block size (<= UINT32_MAX - 2) before using these
// helpers, so capacity arithmetic never wraps a u32 and the byte math (done in
// size_t/u64) never wraps either.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "lz_internal.hpp"

namespace digamma::cuda::detail {

// A small block still gets this many tokens, capped at size + 2.
inline constexpr std::uint32_t kMinTokenCapacity = 1024;

// Token-arena budget of one wave: the sum of the 256-byte-aligned per-block
// token arenas in one device allocation.
inline constexpr std::size_t kTokenArenaBudgetBytes = std::size_t{64} << 20;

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

// Next capacity after an overflow: double, capped at size + 2. Returns
// `current` (the worst case) when there is nothing left to grow.
[[nodiscard]] inline constexpr std::uint32_t grow_token_capacity(std::uint32_t current,
                                                                std::size_t size) noexcept {
    const std::uint32_t maximum = max_token_capacity(size);
    if (current >= maximum) {
        return maximum;
    }
    const std::uint64_t doubled = static_cast<std::uint64_t>(current) * 2;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(doubled, maximum));
}

[[nodiscard]] inline constexpr bool token_arena_wave_fits(std::size_t used_bytes,
                                                         std::size_t next_bytes) noexcept {
    return used_bytes <= kTokenArenaBudgetBytes &&
           next_bytes <= kTokenArenaBudgetBytes - used_bytes;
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

}  // namespace digamma::cuda::detail
