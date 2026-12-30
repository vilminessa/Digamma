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
    if (config.ultra_match) {
        options.match_finder = kUltraParams;
    } else {
        options.match_finder = config.max ? kMaxParams : kFastParams;
    }
    options.max_window = config.max_window;
    options.max_match = lz::kMaxMatchEnc;
    options.rep = config.rep;
    // Only the max/ultra preset searches every REP candidate: in the parser the
    // flag also turns the cost-aware pass on (CostMode::kAuto), which the
    // fast preset must not pay for.
    options.search_all_reps = config.max || config.ultra_match;
    // The max preset defaults to the windowed optimal DP (best ratio, slower
    // encode); fast keeps the greedy walk. An explicit ParseMode overrides.
    // ultra_match uses the same default as max unless explicitly overridden.
    const bool optimal =
        config.parse_mode == ParseMode::kOptimal ||
        (config.parse_mode == ParseMode::kAuto && (config.max || config.ultra_match));
    if (optimal) {
        options.cost_mode = CostMode::kOn;
        options.parse_mode = ParseMode::kOptimal;
    } else {
        options.parse_mode = config.parse_mode;
    }
    options.optimal_window = config.optimal_window;
    options.lit_ctx_bits = config.lit_ctx_bits;
    return options;
}

}  // namespace digamma::codec::dglz2
