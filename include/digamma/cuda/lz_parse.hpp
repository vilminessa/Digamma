#pragma once

// GPU port of the DGLZ2 LZ parser (MatchFinder + parse). Phase 1 is the parity
// oracle: one thread per block runs the exact sequential CPU algorithm. Phase 2
// (lz_decide_blocks) keeps the same token semantics but splits the work: the
// parallel match finder computes the chain match of every position first, and
// the decision kernel then runs only the sequential decisions of a block. Only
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
    // Hash-table size exponent. For CPU parity it must equal
    // codec::dglz2::hash_bits_for_size(data.size()), the value the CPU match
    // finder derives from the block size; lz_parse_blocks and lz_decide_blocks
    // reject anything else (kInvalidArgument). build_match_finder itself takes
    // any exponent in [1, 31] and is the low-level entry point.
    std::uint32_t hash_bits = 16;
    std::uint32_t max_chain = 8;
    std::uint32_t nice_len = 32;
    std::uint32_t lazy = 1;
    std::uint32_t max_window = 1u << 24;
    std::uint32_t max_match = 1u << 20;
    bool rep = true;
    bool search_all_reps = false;
    // 0 = greedy (default), 1 = windowed optimal DP (bit-identical to CPU
    // ParseMode::kOptimal). Optimal is only meaningful for cost-aware parses.
    std::uint8_t parse_mode = 0;
    std::uint8_t lit_ctx_bits = 3;
    std::uint32_t optimal_window = 4096;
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

// Kernel-only timings of one lz_decide_blocks() call, measured with CUDA
// events and summed over the blocks. Transfers and host staging are excluded.
struct ParseTiming {
    double chains_ms = 0.0;     // parallel hash-chain construction
    double find_best_ms = 0.0;  // parallel find_best, one thread per position
    // Decision kernel, one thread per block. Sums every successful wave launch,
    // including retries of blocks whose token arena had to grow; not updated
    // when a launch fails.
    double decide_ms = 0.0;

    [[nodiscard]] double total_ms() const noexcept {
        return chains_ms + find_best_ms + decide_ms;
    }
};

// Parses every block with the two-stage GPU parser: the parallel match finder
// (build_match_finder + find_best_all) followed by the decision kernel. The
// token sequence of every block is the CPU parser's exactly; the decisions
// inside a block are sequential (repeat-distance MTF and lazy acceptance), so
// one thread runs them, one block per lane, while the blocks run in parallel.
// `timing` (optional) receives the kernel-only times; the call synchronizes
// before returning.
[[nodiscard]] core::Result<std::vector<std::vector<ParseToken>>, core::ResourceError>
lz_decide_blocks(std::span<const ParseBlock> blocks, Stream& stream,
                 ParseTiming* timing = nullptr);

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
