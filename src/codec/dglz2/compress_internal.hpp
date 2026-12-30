#pragma once

// Internal encoder seam for codecs that need to vary match-finder depth while
// keeping DGLZ2's preset-controlled parsing, REP and costing behavior.

#include <span>

#include "digamma/codec/detail/dglz2/match_finder.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"

namespace digamma::codec::dglz2::detail {

[[nodiscard]] Result compress_with_match_finder(std::span<const std::byte> data,
                                                const Config& config,
                                                MatchFinderParams match_finder);

}  // namespace digamma::codec::dglz2::detail
