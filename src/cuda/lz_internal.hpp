#pragma once

// Internal bridge between the host-side LZ parse orchestration and the
// parsing kernel (kernels/lz_parse.cu). The GPU parser is the phase-1 oracle:
// one thread per block, the exact sequential algorithm of the CPU parser.

#include <cstdint>

#include <cuda_runtime.h>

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
    std::uint32_t* head = nullptr;         // device scratch, 1 << hash_bits
    std::uint32_t* prev = nullptr;         // device scratch, size entries
    LzParseToken* tokens = nullptr;        // device output arena
    std::uint32_t token_capacity = 0;
    std::uint32_t* token_count = nullptr;  // device output
    std::uint32_t* error = nullptr;        // device output, 1 = token overflow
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
};

struct LzHashChainLaunchArgs {
    const LzHashChain* blocks = nullptr;  // device array
    std::uint32_t block_count = 0;
    cudaStream_t stream = nullptr;
};

[[nodiscard]] cudaError_t lz_hash_chain_launch(const LzHashChainLaunchArgs& args);

// One block's parallel find_best: one thread per position.
struct LzFindBest {
    const std::uint8_t* data = nullptr;
    std::uint32_t size = 0;
    // prev[p] is the largest position below p with the same hash, i.e. exactly
    // the chain head the sequential insert_upto(p) would have left.
    const std::uint32_t* prev = nullptr;  // from LzHashChain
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

// One block's decision pass: the sequential parse loop over the chain
// matches, with the REP and lazy probes measured on the device. Cost-aware
// blocks (search_all_reps with CostMode::kAuto) additionally need the hash
// chain itself: `prev` is the same link array find_best_all walks, so the
// priced pass can rebuild the Pareto front exactly like the CPU.
struct LzDecideBlock {
    const std::uint8_t* data = nullptr;
    std::uint32_t size = 0;
    const LzChainMatch* chain = nullptr;  // [size] find_best_all output
    const std::uint32_t* prev = nullptr;  // [size] chain links, cost-aware path
    std::uint32_t max_chain = 8;          // chain budget, cost-aware path
    std::uint32_t nice_len = 32;
    std::uint32_t lazy = 1;
    std::uint32_t max_window = 1u << 24;
    std::uint32_t max_match = 1u << 20;
    std::uint8_t rep = 1;
    std::uint8_t search_all_reps = 0;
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
    cudaStream_t stream = nullptr;
};

// Launches the decision kernel (one thread per block). Returns the CUDA status
// of the launch.
[[nodiscard]] cudaError_t lz_decide_launch(const LzDecideLaunchArgs& args);

}  // namespace digamma::cuda::detail
