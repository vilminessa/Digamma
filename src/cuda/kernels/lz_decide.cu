// Decision kernel of the DGLZ2 parser (CUDA-first plan, phase 5): the exact
// sequential decision loop of the CPU parser over one block.
//
// Two paths:
//  - plain (the common case): one block per lane, 32 blocks per CTA, consuming
//    the parallel match finder (find_best_all for the chain matches) and probing
//    the REP and lazy candidates on the device;
//  - cost-aware (search_all_reps with CostMode::kAuto): one thread per block, the
//    full priced pass of lz_pass.cuh with the price model in shared memory. It
//    needs the hash chain itself (LzDecideBlock::prev), so it rebuilds the
//    Pareto front exactly like the CPU instead of ranking a single chain match.
//
// Mapping: the repeat-distance MTF state and the lazy acceptance chain every
// decision to the previous one, so a block is sequential by definition; blocks
// are independent, so packing them into the lanes of a warp uses it fully.
// Splitting the decisions of one block across lanes would need speculation.
// The parallel work of the parser - the chain search - already runs one thread
// per position in find_best_all.
//
// Determinism: every block writes its own token arena in strict token order
// and no state crosses blocks, so the output is the CPU token sequence exactly.

#include <cstdint>

#include <cuda_runtime.h>

#include "lz_internal.hpp"
#include "lz_pass.cuh"

namespace digamma::cuda::detail {
namespace {

using lzpass::better_by_length;
using lzpass::Candidate;
using lzpass::kMinMatch;
using lzpass::kMinMatchEnc;
using lzpass::match_length;

// Plain decision loop: the CPU's parse() with MatchFinder::find_best replaced
// by the precomputed chain matches. At position p the parallel find_best_all
// used prev[p] as its first candidate, which is exactly the chain head the
// sequential insert_upto(p) leaves behind, so the chain match is
// position-independent of the decisions.
__device__ void decide_block(const LzDecideBlock& block) {
    const std::uint8_t* const data = block.data;
    const std::uint32_t total = block.size;
    const LzChainMatch* const chain = block.chain;
    LzParseToken* const tokens = block.tokens;
    const std::uint32_t capacity = block.token_capacity;

    const auto best_at = [&](const std::uint32_t* reps, std::uint32_t position,
                             Candidate& best) {
        const auto find_rep = [&](std::uint32_t distance) -> int {
            if (block.rep == 0) {
                return -1;
            }
            for (std::uint32_t index = 0; index < 4; ++index) {
                if (reps[index] == distance) {
                    return static_cast<int>(index);
                }
            }
            return -1;
        };

        bool have = false;
        if (chain[position].distance != 0) {
            const std::uint32_t chain_length = chain[position].length;
            const std::uint32_t chain_distance = chain[position].distance;
            const int rep_index = find_rep(chain_distance);
            // A 4-byte match on a new distance does not pay for its token;
            // keep a REP match and every match longer than kMinMatchEnc.
            if (chain_length > kMinMatchEnc || rep_index >= 0) {
                best = Candidate{chain_length, chain_distance, rep_index, 0, 0};
                have = true;
            }
        }
        if (block.rep == 0) {
            return have;
        }
        const std::uint32_t max_length = min(total - position, block.max_match);
        const std::uint32_t rep_limit = block.search_all_reps != 0 ? 4u : 1u;
        for (std::uint32_t index = 0; index < rep_limit; ++index) {
            const std::uint32_t distance = reps[index];
            if (distance == 0 || distance > position || distance > block.max_window) {
                continue;
            }
            // The MTF state may hold the same distance in several slots (it
            // starts as {1, 1, 1, 1}): search each distinct distance once.
            bool duplicate = false;
            for (std::uint32_t earlier = 0; earlier < index; ++earlier) {
                if (reps[earlier] == distance) {
                    duplicate = true;
                    break;
                }
            }
            if (duplicate) {
                continue;
            }
            // Allow the comparison to reach the current best: a rep of equal
            // length wins, and rep0 may give up one byte. The chain match may
            // already have been classified as a REP, so lower whenever a best
            // exists (same as the CPU).
            std::uint32_t best_length = have ? best.length : 0;
            if (best_length > 0) {
                best_length -= 1;
            }
            const std::uint32_t length =
                match_length(data, position - distance, position, max_length, best_length);
            if (length < kMinMatch) {
                continue;
            }
            const Candidate candidate{length, distance, static_cast<int>(index), 0, 0};
            if (!have || better_by_length(candidate, best)) {
                best = candidate;
                have = true;
            }
        }
        return have;
    };

    const auto rep_use = [](std::uint32_t* reps, std::uint32_t index) {
        const std::uint32_t chosen = reps[index];
        for (std::uint32_t slot = index; slot > 0; --slot) {
            reps[slot] = reps[slot - 1];
        }
        reps[0] = chosen;
    };
    const auto rep_insert = [](std::uint32_t* reps, std::uint32_t distance) {
        for (std::uint32_t slot = 3; slot > 0; --slot) {
            reps[slot] = reps[slot - 1];
        }
        reps[0] = distance;
    };

    std::uint32_t reps[4] = {1, 1, 1, 1};
    std::uint32_t position = 0;
    std::uint32_t literal_start = 0;
    std::uint32_t count = 0;
    bool failed = false;
    while (position < total) {
        Candidate match;
        bool have_match = best_at(reps, position, match);

        std::uint32_t budget = block.lazy;
        while (have_match && match.length < block.nice_len && budget > 0 &&
               position + 1 < total) {
            --budget;
            Candidate next;
            if (best_at(reps, position + 1, next) && next.length > match.length) {
                ++position;
                match = next;
            } else {
                break;
            }
        }

        if (have_match) {
            if (capacity < 2 || capacity - count < 2) {
                failed = true;
                break;
            }
            tokens[count++] = LzParseToken{0, literal_start, position - literal_start, 0, -1};
            tokens[count++] = LzParseToken{1, position, match.length, match.distance,
                                           match.rep_index};
            if (match.rep_index >= 0) {
                rep_use(reps, static_cast<std::uint32_t>(match.rep_index));
            } else {
                rep_insert(reps, match.distance);
            }
            position += match.length;
            literal_start = position;
        } else {
            ++position;
        }
    }
    if (!failed && literal_start < total) {
        if (capacity < 1 || capacity - count < 1) {
            failed = true;
        } else {
            tokens[count++] = LzParseToken{0, literal_start, total - literal_start, 0, -1};
        }
    }
    block.token_count[0] = failed ? 0u : count;
    block.error[0] = failed ? 1u : 0u;
}

__global__ void lz_decide_kernel(const LzDecideBlock* __restrict__ blocks,
                                 std::uint32_t block_count) {
    const std::uint32_t index = blockIdx.x * blockDim.x + threadIdx.x;
    if (index >= block_count) {
        return;
    }
    decide_block(blocks[index]);
}

// Cost-aware decision: the full parse_with_prices() pass, one block per CTA.
// The price model/histograms live in global scratch (too large for shared when
// lit_ctx_bits > 3).
__global__ void lz_decide_priced_kernel(const LzDecideBlock* __restrict__ blocks,
                                        std::uint32_t block_count) {
    const std::uint32_t index = blockIdx.x;
    if (threadIdx.x != 0 || index >= block_count) {
        return;
    }
    const LzDecideBlock& block = blocks[index];
    if (block.dp_scratch == nullptr || block.dp_scratch_bytes < lz_priced_scratch_bytes()) {
        block.token_count[0] = 0;
        block.error[0] = 1;
        return;
    }
    auto* const scratch = static_cast<std::uint8_t*>(block.dp_scratch);
    auto* prices = reinterpret_cast<lzpass::PriceModel*>(scratch);
    auto* histograms =
        reinterpret_cast<lzpass::Histograms*>(scratch + lz_priced_histograms_offset());

    lzpass::PassParams params;
    params.data = block.data;
    params.total = block.size;
    params.prev4 = block.prev4;
    params.max_chain = block.max_chain;
    params.nice_len = block.nice_len;
    params.lazy = block.lazy;
    params.max_window = block.max_window;
    params.max_match = block.max_match;
    params.rep = block.rep != 0;
    params.search_all_reps = block.search_all_reps != 0;
    params.lit_ctx_bits = block.lit_ctx_bits;

    // The chains are already built: prev[position] is the chain head the
    // sequential insert_upto(position) would leave, and nothing is inserted.
    const auto reset = []() {};
    const auto chain_head = [&](std::uint32_t position) { return block.prev[position]; };
    const auto next_link = [&](std::uint32_t candidate) { return block.prev[candidate]; };
    const auto prepare = [](std::uint32_t) {};

    const lzpass::PassResult result =
        lzpass::parse_with_prices(params, block.tokens, block.token_capacity, *prices,
                                  *histograms, reset, chain_head, next_link, prepare);
    block.token_count[0] = result.failed ? 0u : result.count;
    block.error[0] = result.failed ? 1u : 0u;
}

__global__ void lz_decide_optimal_kernel(const LzDecideBlock* __restrict__ blocks,
                                         std::uint32_t block_count) {
    const std::uint32_t index = blockIdx.x;
    if (threadIdx.x != 0 || index >= block_count) {
        return;
    }
    const LzDecideBlock& block = blocks[index];
    if (block.dp_scratch == nullptr || block.dp_scratch_bytes < lz_optimal_scratch_bytes(block.optimal_window)) {
        block.token_count[0] = 0;
        block.error[0] = 1;
        return;
    }

    const std::uint32_t window = lz_optimal_window_clamped(block.optimal_window);
    auto* const scratch = static_cast<std::uint8_t*>(block.dp_scratch);
    auto* const nodes = reinterpret_cast<LzDpNode*>(scratch);
    auto* const steps = reinterpret_cast<LzOptStep*>(scratch + lz_optimal_nodes_bytes(window));
    auto* const model_storage =
        reinterpret_cast<lzpass::PriceModel*>(scratch + lz_optimal_models_offset(window));
    lzpass::PriceModel* const first_model = &model_storage[0];
    lzpass::PriceModel* const tmp_model = &model_storage[1];
    auto* const histograms =
        reinterpret_cast<lzpass::Histograms*>(scratch + lz_optimal_histograms_offset(window));

    lzpass::PassParams params;
    params.data = block.data;
    params.total = block.size;
    params.prev4 = block.prev4;
    params.max_chain = block.max_chain;
    params.nice_len = block.nice_len;
    params.lazy = block.lazy;
    params.max_window = block.max_window;
    params.max_match = block.max_match;
    params.rep = block.rep != 0;
    params.search_all_reps = block.search_all_reps != 0;
    params.lit_ctx_bits = block.lit_ctx_bits;

    const auto reset = []() {};
    const auto chain_head = [&](std::uint32_t position) { return block.prev[position]; };
    const auto next_link = [&](std::uint32_t candidate) { return block.prev[candidate]; };
    const auto prepare = [](std::uint32_t) {};

    // Pass 1: length-based.
    lzpass::PassResult r1 = lzpass::run_pass(params, nullptr, block.tokens, block.token_capacity,
                                             reset, chain_head, next_link, prepare);
    if (r1.failed || !params.search_all_reps || params.total == 0) {
        block.token_count[0] = r1.failed ? 0u : r1.count;
        block.error[0] = r1.failed ? 1u : 0u;
        return;
    }

    // Build first model from pass 1.
    lzpass::build_prices(block.tokens, r1.count, params.data, *first_model, *histograms,
                         params.lit_ctx_bits);
    const std::uint64_t score1 =
        lzpass::token_price(block.tokens, r1.count, params.data, *first_model, params.rep);

    // Pass 2: greedy priced.
    lzpass::PassResult r2 = lzpass::run_pass(params, first_model, block.tokens, block.token_capacity,
                                             reset, chain_head, next_link, prepare);
    if (r2.failed) {
        block.token_count[0] = 0;
        block.error[0] = 1;
        return;
    }
    lzpass::build_prices(block.tokens, r2.count, params.data, *tmp_model, *histograms,
                         params.lit_ctx_bits);
    const std::uint64_t score2 =
        lzpass::token_price(block.tokens, r2.count, params.data, *tmp_model, params.rep);

    // Pass 3: optimal DP (priced by first_model).
    lzpass::PassResult r3 = lzpass::parse_optimal_pass(params, *first_model, window, block.tokens,
                                                       block.token_capacity, nodes, steps, reset,
                                                       chain_head, next_link, prepare);
    if (r3.failed) {
        block.token_count[0] = 0;
        block.error[0] = 1;
        return;
    }
    lzpass::build_prices(block.tokens, r3.count, params.data, *tmp_model, *histograms,
                         params.lit_ctx_bits);
    const std::uint64_t score3 =
        lzpass::token_price(block.tokens, r3.count, params.data, *tmp_model, params.rep);

    // Select best: ties keep earlier candidate (pass1, then pass2, then pass3).
    enum { kBest1 = 1, kBest2 = 2, kBest3 = 3 };
    int best = kBest1;
    std::uint64_t best_score = score1;
    (void)best_score;
    if (score2 < score1) {
        best = kBest2;
        best_score = score2;
    } else {
        best_score = score1;
    }
    if (score3 < best_score) {
        best = kBest3;
    }

    if (best == kBest3) {
        block.token_count[0] = r3.count;
        block.error[0] = 0;
        return;
    }
    if (best == kBest2) {
        // Rerun pass 2 (tokens currently hold pass 3).
        lzpass::PassResult rr = lzpass::run_pass(params, first_model, block.tokens,
                                                 block.token_capacity, reset, chain_head,
                                                 next_link, prepare);
        block.token_count[0] = rr.failed ? 0u : rr.count;
        block.error[0] = rr.failed ? 1u : 0u;
        return;
    }
    // Rerun pass 1 (tokens currently hold pass 2 or 3).
    lzpass::PassResult rr = lzpass::run_pass(params, nullptr, block.tokens, block.token_capacity,
                                             reset, chain_head, next_link, prepare);
    block.token_count[0] = rr.failed ? 0u : rr.count;
    block.error[0] = rr.failed ? 1u : 0u;
}

}  // namespace

cudaError_t lz_decide_launch(const LzDecideLaunchArgs& args) {
    if (args.block_count != 0) {
        // One block per lane: a block's decisions are sequential, different
        // blocks are not.
        constexpr std::uint32_t kThreads = 32;
        const dim3 grid((args.block_count + kThreads - 1) / kThreads);
        lz_decide_kernel<<<grid, kThreads, 0, args.stream>>>(args.blocks, args.block_count);
        if (const cudaError_t status = cudaGetLastError(); status != cudaSuccess) {
            return status;
        }
    }
    if (args.priced_block_count != 0) {
        lz_decide_priced_kernel<<<args.priced_block_count, 1, 0, args.stream>>>(
            args.priced_blocks, args.priced_block_count);
        if (const cudaError_t status = cudaGetLastError(); status != cudaSuccess) {
            return status;
        }
    }
    if (args.optimal_block_count != 0) {
        lz_decide_optimal_kernel<<<args.optimal_block_count, 1, 0, args.stream>>>(
            args.optimal_blocks, args.optimal_block_count);
        if (const cudaError_t status = cudaGetLastError(); status != cudaSuccess) {
            return status;
        }
    }
    return cudaSuccess;
}

}  // namespace digamma::cuda::detail
