#pragma once

// LZ encoder: turns a block into the six token streams plus the LZ header.

#include <cstddef>
#include <cstdint>
#include <span>

#include "digamma/codec/detail/lz/header.hpp"
#include "digamma/codec/detail/lz/match_finder.hpp"
#include "digamma/codec/detail/lz/streams.hpp"

namespace digamma::codec::lz {

struct Config {
    MatchFinderParams match_finder = kFastParams;
    uint32_t max_window = kMaxWindow;
    uint8_t segment_shift = 16;
    bool window_block = true;
    bool table_per_segment = false;
};

// "fast" preset (short chains, no deep lazy search).
[[nodiscard]] Config fast_config();

// "max" preset (long chains, deeper lazy search).
[[nodiscard]] Config max_config();

// Header describing a block of uncompressed_size bytes encoded with config.
[[nodiscard]] LzHeader make_header(std::size_t uncompressed_size, const Config& config);

// Parses data and distributes the tokens over the six streams and segments.
// Deterministic: the same input and config always produce the same output.
[[nodiscard]] LzStreams encode(std::span<const std::byte> data, const Config& config);

}  // namespace digamma::codec::lz
