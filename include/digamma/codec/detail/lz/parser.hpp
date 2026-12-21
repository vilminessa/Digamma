#pragma once

// Greedy + lazy LZ parser producing the token sequence
// (LitRun k)(Match l d) ... (LitRun kt).

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/detail/lz/match_finder.hpp"

namespace digamma::codec::lz {

struct Token {
    enum class Kind : uint8_t {
        kLiteralRun,
        kMatch,
    };

    Kind kind = Kind::kLiteralRun;
    uint32_t position = 0;  // start position of the token
    uint32_t length = 0;    // literal-run length or match length
    uint32_t distance = 0;  // match distance, 0 for a literal run
};

// Splits data into tokens. A literal run of length 0 is emitted between two
// consecutive matches; a trailing empty run is omitted.
[[nodiscard]] std::vector<Token> parse(std::span<const std::byte> data, MatchFinderParams params,
                                      uint32_t max_window = kMaxWindow);

}  // namespace digamma::codec::lz
