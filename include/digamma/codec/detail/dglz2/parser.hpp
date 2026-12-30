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
//
// Cost-aware parse (the max preset, parse_mode 1): the first pass builds the
// token streams, their histograms are turned into a price model (1/16 bit
// units), and a second pass decides by price instead of length: literal price
// per LIT context, ML price, REP code price or D0+D1+D2. The cheaper of the
// two parses (by modelled payload size) is returned.
//
// Optimal parse (ParseMode::kOptimal, opt-in): the priced pass is a windowed
// dynamic program instead of a greedy walk. cost[p] is the minimum price to
// reach position p, with transitions for a literal, a match (lengths from the
// Pareto front of the match finder) and REP0..REP3. Each node keeps the
// REP/MTF state of its best path, and LL values are charged when a literal run
// closes. The window is ParseOptions::optimal_window. The fast preset
// (parse_mode 0) keeps the length-based parse.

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

    [[nodiscard]] bool operator==(const Token&) const = default;
};

static_assert(sizeof(Token) == 16, "Token is the hot per-token type: keep it at 16 bytes");

// Cost-aware parse selection. kAuto turns it on for the max preset
// (parse_mode 1, i.e. search_all_reps) and leaves the fast preset on the
// length-based parse; kOff/kOn force it (tests, experiments).
enum class CostMode : std::uint8_t {
    kAuto,
    kOff,
    kOn,
};

// Selects the priced parser. kAuto keeps the greedy priced walk (the max
// preset's default); kOptimal opts into the windowed optimal DP; kGreedy forces
// the walk even when the preset would ask for more (tests, experiments).
enum class ParseMode : std::uint8_t {
    kAuto,
    kGreedy,
    kOptimal,
};

struct ParseOptions {
    MatchFinderParams match_finder = kFastParams;
    std::uint32_t max_window = lz::kMaxWindow;
    std::uint32_t max_match = lz::kMaxMatchEnc;
    bool rep = true;
    bool search_all_reps = false;  // true: try rep0..rep3 as candidates; false: rep0 only
    CostMode cost_mode = CostMode::kAuto;
    ParseMode parse_mode = ParseMode::kAuto;
    // Look-ahead window (positions) of the optimal DP (ParseMode::kOptimal).
    // Clamped to [64, 65536]; 4096 is the ratio/speed compromise.
    std::uint32_t optimal_window = 4096;
    // LIT context width used by the price model (0..8). Mirrors the encoder's
    // lit_ctx_bits so the parser prices literals with the same context model.
    std::uint8_t lit_ctx_bits = 3;
};

// Splits data into tokens. A literal run of length 0 is emitted between two
// consecutive matches; a trailing empty run is omitted. Deterministic.
[[nodiscard]] std::vector<Token> parse(std::span<const std::byte> data, const ParseOptions& options);

}  // namespace digamma::codec::dglz2
