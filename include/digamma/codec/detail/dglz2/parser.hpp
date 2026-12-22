#pragma once

// DGLZ2 parser: greedy + lazy LZ parsing with repeat distances.
//
// The token sequence is the v1 one, (LitRun k)(Match l d) ... (LitRun kt),
// extended with REP codes: when repeat distances are enabled every match also
// records whether it reuses rep[i] (rep_index 0..3) or a new distance
// (rep_index -1, the distance is written as D0/D1/D2). The repeat state is
// move-to-front, initialised to {1, 1, 1, 1}:
//
//   code i (0..3):  d = rep[i]; shift rep[0..i-1] down; rep[0] = d
//   new distance d: rep = {d, rep[0], rep[1], rep[2]}
//
// A repeated match may be as short as kMinMatch (3) because no distance bytes
// are spent on it; a new-distance match stays at kMinMatchEnc (4).

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/detail/dglz2/match_finder.hpp"
#include "digamma/codec/lz/common.hpp"

namespace digamma::codec::dglz2 {

struct Token {
    enum class Kind : std::uint8_t {
        kLiteralRun,
        kMatch,
    };

    // 16 bytes: the three 32-bit fields first, then the two small ones. The
    // order is part of the aggregate layout; use the factories below.
    std::uint32_t position = 0;      // start position of the token
    std::uint32_t length = 0;        // literal-run length or match length
    std::uint32_t distance = 0;      // match distance, 0 for a literal run
    std::int8_t rep_index = -1;      // 0..3 reused rep distance, -1 new distance / literal run
    Kind kind = Kind::kLiteralRun;

    [[nodiscard]] static Token literal(std::uint32_t position, std::uint32_t length) noexcept {
        return Token{position, length, 0, -1, Kind::kLiteralRun};
    }

    [[nodiscard]] static Token match(std::uint32_t position, std::uint32_t length,
                                    std::uint32_t distance, std::int8_t rep_index) noexcept {
        return Token{position, length, distance, rep_index, Kind::kMatch};
    }
};

static_assert(sizeof(Token) == 16, "Token is the hot per-token type: keep it at 16 bytes");

struct ParseOptions {
    MatchFinderParams match_finder = kFastParams;
    std::uint32_t max_window = lz::kMaxWindow;
    std::uint32_t max_match = lz::kMaxMatchEnc;
    bool rep = true;
    bool search_all_reps = false;  // true: try rep0..rep3 as candidates; false: rep0 only
};

// Splits data into tokens. A literal run of length 0 is emitted between two
// consecutive matches; a trailing empty run is omitted. Deterministic.
[[nodiscard]] std::vector<Token> parse(std::span<const std::byte> data, const ParseOptions& options);

}  // namespace digamma::codec::dglz2
