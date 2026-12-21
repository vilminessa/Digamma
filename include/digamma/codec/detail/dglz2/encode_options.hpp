#pragma once

// Assembly of the encoder's parser options.
//
// compress() and the phase-timing probe of the ratio report both build their
// ParseOptions through parse_options_for(), so the probe times exactly the
// production parse settings. In particular the match-finder hash table is
// sized from the block size (not from the preset): a probe that copies the
// preset fields by hand silently loses that line and measures a different
// parse.

#include <cstddef>

#include "digamma/codec/detail/dglz2/match_finder.hpp"
#include "digamma/codec/detail/dglz2/parser.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"

namespace digamma::codec::dglz2 {

// The ParseOptions compress() runs on a block of `size` bytes.
[[nodiscard]] inline ParseOptions parse_options_for(const Config& config, std::size_t size) noexcept {
    ParseOptions options;
    options.match_finder = config.max ? kMaxParams : kFastParams;
    // The hash table scales with the block: 16 bits for tiny blocks up to 22
    // bits (16 MiB of head entries) for blocks of 8 MiB and more.
    options.match_finder.hash_bits = hash_bits_for_size(size);
    options.max_window = config.max_window;
    options.max_match = lz::kMaxMatchEnc;
    options.rep = config.rep;
    options.search_all_reps = config.max;
    return options;
}

}  // namespace digamma::codec::dglz2
