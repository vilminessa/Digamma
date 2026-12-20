#pragma once

// Hash-chain match finder (v1).
//
// head[1 << hash_bits] holds the newest position with a given 4-byte hash and
// prev[position] links each position to the previous one with the same hash
// (kNil terminates a chain). Positions are inserted exactly once, in
// increasing order, before any search at a later position, so a chain only
// ever contains positions older than the one being searched.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "digamma/codec/lz/common.hpp"

namespace digamma::codec::lz {

struct MatchFinderParams {
    uint32_t hash_bits = 16;
    uint32_t max_chain = 8;
    uint32_t nice_len = 32;
    uint32_t lazy = 1;
};

inline constexpr MatchFinderParams kFastParams{16, 8, 32, 1};
inline constexpr MatchFinderParams kMaxParams{18, 128, 96, 2};

struct Match {
    uint32_t length = 0;
    uint32_t distance = 0;
};

class MatchFinder {
public:
    // Throws std::invalid_argument for hash_bits outside [1, 31], a window
    // outside [1, kMaxWindow] or an input that does not fit 32-bit positions.
    MatchFinder(std::span<const std::byte> data, MatchFinderParams params, uint32_t max_window = kMaxWindow);

    // Inserts every position in [inserted(), position). Idempotent for a
    // position that is already inserted.
    void insert_upto(uint32_t position);

    // Best match at position against the already inserted positions. Matches
    // shorter than kMinMatchEnc are not reported.
    [[nodiscard]] std::optional<Match> find_best(uint32_t position);

    [[nodiscard]] uint32_t inserted() const noexcept { return inserted_; }

private:
    [[nodiscard]] uint32_t hash4(uint32_t position) const noexcept;

    // hash4() memoized per position: a searched position is inserted later,
    // so without the cache every hash would be computed twice.
    [[nodiscard]] uint32_t cached_hash(uint32_t position) noexcept;

    [[nodiscard]] uint32_t match_length(uint32_t candidate, uint32_t position, uint32_t max_length,
                                       uint32_t best_length) const noexcept;

    std::span<const std::byte> data_;
    MatchFinderParams params_;
    uint32_t max_window_;
    std::vector<uint32_t> head_;
    std::vector<uint32_t> prev_;
    std::vector<uint32_t> hash_cache_;  // hash + 1, 0 means "not computed yet"
    uint32_t inserted_ = 0;
};

}  // namespace digamma::codec::lz
