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

    Kind kind = Kind::kLiteralRun;
    std::uint32_t position = 0;  // start position of the token
    std::uint32_t length = 0;    // literal-run length or match length
    std::uint32_t distance = 0;  // match distance, 0 for a literal run
    int rep_index = -1;         // 0..3 reused rep distance, -1 new distance / literal run
};

struct ParseOptions {
    MatchFinderParams match_finder = kFastParams;
    std::uint32_t max_window = lz::kMaxWindow;
    std::uint32_t max_match = lz::kMaxMatchEnc;
    bool rep = true;
    bool search_all_reps = false;  // max preset: try rep0..rep3, else rep0 only
    // Compare candidates by an estimated price instead of length alone: the
    // literal price comes from a first pass over the block, the match price
    // from approximate ML/distance/REP prices. Off keeps the length-based
    // parse byte-identical to the historical one.
    bool cost_parse = false;
};

// Splits data into tokens. A literal run of length 0 is emitted between two
// consecutive matches; a trailing empty run is omitted. Deterministic.
[[nodiscard]] std::vector<Token> parse(std::span<const std::byte> data, const ParseOptions& options);

}  // namespace digamma::codec::dglz2
