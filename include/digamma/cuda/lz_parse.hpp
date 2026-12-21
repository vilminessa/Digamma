#pragma once

// GPU port of the DGLZ2 LZ parser (MatchFinder + parse). Phase 1 is the parity
// oracle: one thread per block runs the exact sequential CPU algorithm. Only
// available in a CUDA build (DIGAMMA_WITH_CUDA=ON).

#include <cstdint>
#include <span>
#include <vector>

#include "digamma/config.hpp"

#if DIGAMMA_HAS_CUDA

#include "digamma/core/errors.hpp"
#include "digamma/core/resources.hpp"
#include "digamma/cuda/buffer.hpp"

namespace digamma::cuda {

// Mirror of the codec's MatchFinderParams plus the ParseOptions fields the
// parser uses, so this header stays free of codec detail headers.
struct ParseParams {
    std::uint32_t hash_bits = 16;
    std::uint32_t max_chain = 8;
    std::uint32_t nice_len = 32;
    std::uint32_t lazy = 1;
    std::uint32_t max_window = 1u << 24;
    std::uint32_t max_match = 1u << 20;
    bool rep = true;
    bool search_all_reps = false;
};

// One block to parse.
struct ParseBlock {
    std::span<const std::byte> data;
    ParseParams params;
};

// One token, a mirror of codec::dglz2::Token.
struct ParseToken {
    std::uint32_t kind = 0;  // 0 = literal run, 1 = match
    std::uint32_t position = 0;
    std::uint32_t length = 0;
    std::uint32_t distance = 0;
    std::int32_t rep_index = -1;
};

// Parses every block on the GPU and returns the tokens of each one, in block
// order. The result is the CPU parser's token sequence exactly (same
// MatchFinder and parse rules); the call synchronizes before returning.
[[nodiscard]] core::Result<std::vector<std::vector<ParseToken>>, core::ResourceError>
lz_parse_blocks(std::span<const ParseBlock> blocks, Stream& stream);

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
