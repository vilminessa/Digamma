#pragma once

// Hash-chain match finder of DGLZ2 (v2).
//
// head[1 << hash_bits] holds the newest position with a given 5-byte hash and
// prev[position] links each position to the previous one with the same hash
// (kNil terminates a chain). Positions are inserted exactly once, in
// increasing order, before any search at a later position, so a chain only
// ever contains positions older than the one being searched.
//
// A 5-byte hash keeps chains shorter than v1's 4-byte hash on the same table
// size, so the same chain budget explores better candidates.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "digamma/codec/lz/common.hpp"

namespace digamma::codec::dglz2 {

struct MatchFinderParams {
    std::uint32_t hash_bits = 16;
    std::uint32_t max_chain = 8;
    std::uint32_t nice_len = 32;
    std::uint32_t lazy = 1;
};

inline constexpr MatchFinderParams kFastParams{16, 8, 32, 1};
inline constexpr MatchFinderParams kMaxParams{18, 128, 96, 2};

// Hash table size for a block of `size` bytes: clamp(floor(log2(size)) - 1,
// 16, 22). The head table is 4 * 2^bits bytes (256 KiB .. 16 MiB), so the
// table grows with the block instead of staying at a preset constant.
[[nodiscard]] constexpr std::uint32_t hash_bits_for_size(std::size_t size) noexcept {
    std::uint32_t bits = 16;
    while (bits < 22 && (std::size_t{1} << (bits + 2)) <= size) {
        ++bits;
    }
    return bits;
}

struct Match {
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

    // Best chain match at position against the already inserted positions.
    // Matches shorter than kMinMatchEnc are not reported; the length is
    // capped at max_len.
    [[nodiscard]] std::optional<Match> find_best(std::uint32_t position,
                                                std::uint32_t max_len = lz::kMaxMatchEnc) const;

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

    std::span<const std::byte> data_;
    MatchFinderParams params_;
    std::uint32_t max_window_;
    std::vector<std::uint32_t> head_;
    std::vector<std::uint32_t> prev_;
    std::uint32_t inserted_ = 0;
};

}  // namespace digamma::codec::dglz2
