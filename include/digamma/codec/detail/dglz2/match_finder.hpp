#pragma once

// Hash-chain match finder of DGLZ2 (v2).
//
// head[1 << hash_bits] holds the newest position with a given 5-byte hash and
// prev[position] links each position to the previous one with the same hash
// (kNil terminates a chain). Positions are inserted exactly once, in
// increasing order, before any search at a later position, so a chain only
// ever contains positions older than the one being searched. The table size is
// derived from the block size by hash_bits_for_size().
//
// A 5-byte hash keeps chains shorter than v1's 4-byte hash on the same table
// size, so the same chain budget explores better candidates.
//
// A second, chainless head4[1 << (hash_bits - 2)] holds the newest position
// with a given 4-byte hash. Both find_best and find_pareto probe it once
// before the chain walk: a 4-byte match at a new distance never appears in the
// 5-byte chain (its 5th byte differs). Every inserted position with the same
// 4 bytes updates the same head4 bucket, so for a true match the h4 head is
// never older than an h5 candidate; hash collisions only make a candidate miss
// the byte-wise match_length check. A quarter of the size of head keeps the
// extra memory at 2^(bits-2) entries instead of doubling the head table.

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "digamma/codec/lz/common.hpp"

namespace digamma::codec::dglz2 {

struct MatchFinderParams {
    std::uint32_t max_chain = 8;
    std::uint32_t nice_len = 32;
    std::uint32_t lazy = 1;
};

inline constexpr MatchFinderParams kFastParams{8, 32, 1};
inline constexpr MatchFinderParams kMaxParams{128, 96, 2};
inline constexpr MatchFinderParams kUltraParams{512, 256, 3};

// Hash table size for a block of `size` bytes: clamp(floor(log2(size)) - 1,
// 16, 22) = clamp(bit_width(size) - 2, 16, 22). The head table is
// 4 * 2^bits bytes (256 KiB .. 16 MiB), so the table grows with the block
// instead of staying at a preset constant.
[[nodiscard]] constexpr std::uint32_t hash_bits_for_size(std::size_t size) noexcept {
    const std::uint32_t width = size == 0 ? 0 : static_cast<std::uint32_t>(std::bit_width(size));
    const std::uint32_t bits = width > 2 ? width - 2 : 0;
    return std::clamp(bits, 16u, 22u);
}

struct Match {
    std::uint32_t length = 0;
    std::uint32_t distance = 0;
};

// One non-dominated (length, distance) pair of a position.
struct MatchCandidate {
    std::uint32_t length = 0;
    std::uint32_t distance = 0;
};

class MatchFinder {
public:
    MatchFinder(std::span<const std::byte> data, MatchFinderParams params,
                std::uint32_t max_window = lz::kMaxWindow);

    // Inserts every position in [inserted(), position). Idempotent for a
    // position that is already inserted.
    void insert_upto(std::uint32_t position);

    // Inserts every position in [inserted(), position) and returns the hash
    // bucket of `position` (nullopt when it has no full 5-gram). The hash of
    // the searched position is then computed exactly once: hand the result to
    // find_best(position, hash, max_len).
    [[nodiscard]] std::optional<std::uint32_t> insert_upto_and_hash(std::uint32_t position);

    // Best chain match at position against the already inserted positions.
    // Matches shorter than kMinMatchEnc are not reported; the length is
    // capped at max_len.
    [[nodiscard]] std::optional<Match> find_best(std::uint32_t position,
                                                std::uint32_t max_len = lz::kMaxMatchEnc) const;

    // Same search with the hash bucket of `position` already known.
    [[nodiscard]] std::optional<Match> find_best(std::uint32_t position, std::uint32_t hash,
                                                std::uint32_t max_len) const;

    // Enumerates the Pareto front of matches at `position`: every candidate is
    // non-dominated, i.e. a shorter one is always closer, so longer lengths
    // trade against larger distances. Written to `out` ordered by decreasing
    // length (at most out.size() of them), the walk stops at nice_len like
    // find_best. Returns the number of candidates written. Used by the optimal
    // parse only; find_best is unchanged.
    std::size_t find_pareto(std::uint32_t position, std::uint32_t hash, std::uint32_t max_len,
                            std::span<MatchCandidate> out) const;

    // Length of the match between candidate and position (overlap included),
    // capped at max_len. `best_len` is the length already found at position:
    // the function returns 0 early when it cannot be beaten.
    [[nodiscard]] std::uint32_t match_length(std::uint32_t candidate, std::uint32_t position,
                                             std::uint32_t max_len,
                                             std::uint32_t best_len = 0) const noexcept;

    [[nodiscard]] std::uint32_t inserted() const noexcept {
        return inserted_;
    }

private:
    [[nodiscard]] std::uint32_t hash5(std::uint32_t position) const noexcept;
    [[nodiscard]] std::uint32_t hash4(std::uint32_t position) const noexcept;

    std::span<const std::byte> data_;
    MatchFinderParams params_;
    std::uint32_t max_window_;
    std::uint32_t hash_bits_ = 16;
    std::uint32_t hash4_bits_ = 14;
    std::vector<std::uint32_t> head_;
    std::vector<std::uint32_t> head4_;
    std::vector<std::uint32_t> prev_;
    std::uint32_t inserted_ = 0;
};

}  // namespace digamma::codec::dglz2
