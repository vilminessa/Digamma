#pragma once

// Assembly of the encoder's parser options.
//
// compress() and the phase-timing probe of the ratio report both build their
// ParseOptions through parse_options_for(), so the probe times exactly the
// production parse settings. A probe that copies the preset fields by hand
// silently drifts and measures a different parse.

#include "digamma/codec/detail/dglz2/match_finder.hpp"
#include "digamma/codec/detail/dglz2/parser.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"

namespace digamma::codec::dglz2 {

// The ParseOptions compress() runs on a block. The match-finder hash table is
// sized from the block inside MatchFinder, not from a preset field.
[[nodiscard]] inline ParseOptions parse_options_for(const Config& config) noexcept {
    ParseOptions options;
    options.match_finder = config.max ? kMaxParams : kFastParams;
    options.max_window = config.max_window;
    options.max_match = lz::kMaxMatchEnc;
    options.rep = config.rep;
    // Only the max preset searches every REP candidate: in the parser the
    // flag also turns the cost-aware pass on (CostMode::kAuto), which the
    // fast preset must not pay for.
    options.search_all_reps = config.max;
    // Optimal DP is opt-in through Config; kAuto keeps the greedy walk.
    options.parse_mode = config.parse_mode;
    options.optimal_window = config.optimal_window;
    return options;
}

}  // namespace digamma::codec::dglz2
