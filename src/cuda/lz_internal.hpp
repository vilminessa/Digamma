#pragma once

// Internal bridge between the host-side LZ parse orchestration and the
// parsing kernel (kernels/lz_parse.cu). The GPU parser is the phase-1 oracle:
// one thread per block, the exact sequential algorithm of the CPU parser.

#include <cstdint>

#include <cuda_runtime.h>

#include "digamma/codec/detail/dglz2/price_model.hpp"

namespace digamma::cuda::detail {

// One token of the DGLZ2 parser, a mirror of codec::dglz2::Token.
struct LzParseToken {
    std::uint32_t kind = 0;  // 0 = literal run, 1 = match
    std::uint32_t position = 0;
    std::uint32_t length = 0;
    std::uint32_t distance = 0;
    std::int32_t rep_index = -1;
};

// One block parsed by one thread.
struct LzParseBlock {
    const std::uint8_t* data = nullptr;
    std::uint32_t size = 0;
    std::uint32_t hash_bits = 16;
    std::uint32_t max_chain = 8;
    std::uint32_t nice_len = 32;
    std::uint32_t lazy = 1;
    std::uint32_t max_window = 1u << 24;
    std::uint32_t max_match = 1u << 20;
    std::uint8_t rep = 1;
    std::uint8_t search_all_reps = 0;
    std::uint8_t parse_mode = 0;           // 0 = greedy, 1 = optimal DP
    std::uint8_t lit_ctx_bits = 3;
    std::uint32_t optimal_window = 4096;
    std::uint32_t* head = nullptr;         // device scratch, 1 << hash_bits
    std::uint32_t* head4 = nullptr;        // device scratch, 1 << (hash_bits - 2)
    std::uint32_t* prev = nullptr;         // device scratch, size entries
    LzParseToken* tokens = nullptr;        // device output arena
    std::uint32_t token_capacity = 0;
    std::uint32_t* token_count = nullptr;  // device output
    std::uint32_t* error = nullptr;        // device output, 1 = token overflow
    void* scratch = nullptr;               // device scratch for priced model/histograms
    std::uint32_t scratch_bytes = 0;
};

struct LzParseLaunchArgs {
    const LzParseBlock* blocks = nullptr;  // device array
    std::uint32_t block_count = 0;
    cudaStream_t stream = nullptr;
};

// Launches the parse kernel (one thread per block). Returns the CUDA status of
// the launch.
[[nodiscard]] cudaError_t lz_parse_launch(const LzParseLaunchArgs& args);

// --- Parallel hash chains (phase 2) ---------------------------------------

// One block's hash-chain construction. Every pointer refers to device memory
// owned by the host wrapper.
struct LzHashChain {
    const std::uint8_t* data = nullptr;
    std::uint32_t size = 0;
    std::uint32_t hash_bits = 16;
    std::uint32_t* hash = nullptr;    // scratch [size], kNil when p + 5 > size
    std::uint32_t* offsets = nullptr; // scratch [buckets + 1], exclusive prefix
    std::uint32_t* cursor = nullptr;  // scratch [buckets], consumed by the scatter
    std::uint32_t* sorted = nullptr;  // scratch [size], positions by (hash, position)
    std::uint32_t* temp = nullptr;    // scratch [size], per-bucket sort workspace
    std::uint32_t* head = nullptr;    // output [buckets], last position per bucket
    std::uint32_t* prev = nullptr;    // output [size], previous position with the
                                     // same hash (kNil for the first one)
    std::uint32_t* prev4 = nullptr;   // output [size], previous position with the
                                     // same 4-byte hash (kNil for the first one)
};

struct LzHashChainLaunchArgs {
    const LzHashChain* blocks = nullptr;  // device array
    std::uint32_t block_count = 0;
    cudaStream_t stream = nullptr;
};

[[nodiscard]] cudaError_t lz_hash_chain_launch(const LzHashChainLaunchArgs& args);
// Builds prev4 (4-byte chainless predecessor) reusing hash/offsets/cursor/sorted/temp.
// `args.blocks` must have hash_bits set to the 4-byte hash bits and prev = prev4.
[[nodiscard]] cudaError_t lz_hash_chain4_launch(const LzHashChainLaunchArgs& args);

// One block's parallel find_best: one thread per position.
struct LzFindBest {
    const std::uint8_t* data = nullptr;
    std::uint32_t size = 0;
    // prev[p] is the largest position below p with the same hash, i.e. exactly
    // the chain head the sequential insert_upto(p) would have left.
    const std::uint32_t* prev = nullptr;   // from LzHashChain (5-byte)
    const std::uint32_t* prev4 = nullptr;  // from LzHashChain (4-byte head probe)
    std::uint32_t max_chain = 8;
    std::uint32_t nice_len = 32;
    std::uint32_t max_window = 1u << 24;
    std::uint32_t max_match = 1u << 20;
    std::uint32_t* lengths = nullptr;    // output [size]
    std::uint32_t* distances = nullptr;  // output [size]
};

struct LzFindBestLaunchArgs {
    const LzFindBest* blocks = nullptr;  // device array
    std::uint32_t block_count = 0;
    cudaStream_t stream = nullptr;
};

[[nodiscard]] cudaError_t lz_find_best_launch(const LzFindBestLaunchArgs& args);

// --- Decision kernel (phase 5) -------------------------------------------

// Best chain match of one position, the layout of cuda::PositionMatch
// (lz_match.hpp): the output of find_best_all.
struct LzChainMatch {
    std::uint32_t length = 0;
    std::uint32_t distance = 0;
};

// DP node for the windowed optimal parse (mirrors CPU parser.cpp DpNode).
// Stored in global scratch; one array of (optimal_window + 1) per optimal block.
struct LzDpNode {
    std::uint64_t price = ~std::uint64_t{0};
    std::uint64_t key = ~std::uint64_t{0};
    std::uint32_t previous = 0;
    std::uint32_t length = 0;
    std::uint32_t distance = 0;
    std::uint32_t run = 0;
    std::int8_t rep_index = -1;
    bool match = false;
    std::uint8_t pad0 = 0;
    std::uint8_t pad1 = 0;
    std::uint32_t reps[4] = {1, 1, 1, 1};
};

struct LzOptStep {
    std::uint32_t previous = 0;
    std::uint32_t length = 0;
    std::uint32_t distance = 0;
    std::int8_t rep_index = -1;
    bool match = false;
    std::uint8_t pad0 = 0;
    std::uint8_t pad1 = 0;
};

#if defined(__CUDACC__)
#define DIGAMMA_LZ_HD __host__ __device__
#else
#define DIGAMMA_LZ_HD
#endif

[[nodiscard]] DIGAMMA_LZ_HD inline std::uint32_t lz_optimal_window_clamped(std::uint32_t window) noexcept {
    if (window < 64) {
        return 64;
    }
    if (window > 65536) {
        return 65536;
    }
    return window;
}

[[nodiscard]] DIGAMMA_LZ_HD inline std::size_t lz_align_up(std::size_t value,
                                                              std::size_t alignment) noexcept {
    return (value + alignment - 1) & ~(alignment - 1);
}

[[nodiscard]] DIGAMMA_LZ_HD inline std::size_t lz_priced_scratch_bytes() noexcept {
    // Histograms contains uint64_t arrays and must be 8-byte aligned.
    return lz_align_up(sizeof(price::Model), alignof(price::Histograms)) +
           sizeof(price::Histograms);
}

[[nodiscard]] DIGAMMA_LZ_HD inline std::size_t lz_optimal_scratch_bytes(
    std::uint32_t optimal_window) noexcept {
    const std::size_t window = lz_optimal_window_clamped(optimal_window);
    // dp nodes + backtrack steps + 2 price models + 1 histogram scratch.
    const std::size_t nodes_bytes = (window + 1) * sizeof(LzDpNode);
    const std::size_t steps_bytes = window * sizeof(LzOptStep);
    const std::size_t models_off = lz_align_up(nodes_bytes + steps_bytes, alignof(price::Model));
    const std::size_t hists_off =
        lz_align_up(models_off + 2 * sizeof(price::Model), alignof(price::Histograms));
    return hists_off + sizeof(price::Histograms);
}

[[nodiscard]] DIGAMMA_LZ_HD inline std::size_t lz_priced_histograms_offset() noexcept {
    return lz_align_up(sizeof(price::Model), alignof(price::Histograms));
}

[[nodiscard]] DIGAMMA_LZ_HD inline std::size_t lz_optimal_nodes_bytes(
    std::uint32_t optimal_window) noexcept {
    const std::size_t window = lz_optimal_window_clamped(optimal_window);
    return (window + 1) * sizeof(LzDpNode);
}

[[nodiscard]] DIGAMMA_LZ_HD inline std::size_t lz_optimal_steps_bytes(
    std::uint32_t optimal_window) noexcept {
    const std::size_t window = lz_optimal_window_clamped(optimal_window);
    return window * sizeof(LzOptStep);
}

[[nodiscard]] DIGAMMA_LZ_HD inline std::size_t lz_optimal_models_offset(
    std::uint32_t optimal_window) noexcept {
    return lz_align_up(lz_optimal_nodes_bytes(optimal_window) + lz_optimal_steps_bytes(optimal_window),
                       alignof(price::Model));
}

[[nodiscard]] DIGAMMA_LZ_HD inline std::size_t lz_optimal_histograms_offset(
    std::uint32_t optimal_window) noexcept {
    return lz_align_up(lz_optimal_models_offset(optimal_window) + 2 * sizeof(price::Model),
                       alignof(price::Histograms));
}

// One block's decision pass: the sequential parse loop over the chain
// matches, with the REP and lazy probes measured on the device. Cost-aware
// blocks (search_all_reps with CostMode::kAuto) additionally need the hash
// chain itself: `prev` is the same link array find_best_all walks, so the
// priced pass can rebuild the Pareto front exactly like the CPU.
// Optimal blocks (parse_mode == 1) additionally need a DP scratch buffer.
struct LzDecideBlock {
    const std::uint8_t* data = nullptr;
    std::uint32_t size = 0;
    const LzChainMatch* chain = nullptr;  // [size] find_best_all output
    const std::uint32_t* prev = nullptr;  // [size] chain links, cost-aware path
    const std::uint32_t* prev4 = nullptr; // [size] 4-byte previous position, cost-aware path
    std::uint32_t max_chain = 8;          // chain budget, cost-aware path
    std::uint32_t nice_len = 32;
    std::uint32_t lazy = 1;
    std::uint32_t max_window = 1u << 24;
    std::uint32_t max_match = 1u << 20;
    std::uint8_t rep = 1;
    std::uint8_t search_all_reps = 0;
    std::uint8_t parse_mode = 0;          // 0 = greedy, 1 = optimal DP
    std::uint8_t lit_ctx_bits = 3;
    std::uint32_t optimal_window = 4096;
    void* dp_scratch = nullptr;            // device scratch for DP/priced models
    std::uint32_t dp_scratch_bytes = 0;
    LzParseToken* tokens = nullptr;        // device output arena
    std::uint32_t token_capacity = 0;
    std::uint32_t* token_count = nullptr;  // device output
    std::uint32_t* error = nullptr;        // device output, 1 = token overflow
};

struct LzDecideLaunchArgs {
    const LzDecideBlock* blocks = nullptr;  // device array, plain path
    std::uint32_t block_count = 0;
    // Cost-aware blocks: one thread per block with the price model in shared
    // memory. Empty when no block needs it.
    const LzDecideBlock* priced_blocks = nullptr;
    std::uint32_t priced_block_count = 0;
    // Optimal blocks (cost-aware + ParseMode::kOptimal): one thread per block,
    // DP nodes in global scratch.
    const LzDecideBlock* optimal_blocks = nullptr;
    std::uint32_t optimal_block_count = 0;
    cudaStream_t stream = nullptr;
};

// Launches the decision kernel (one thread per block). Returns the CUDA status
// of the launch.
[[nodiscard]] cudaError_t lz_decide_launch(const LzDecideLaunchArgs& args);

}  // namespace digamma::cuda::detail
