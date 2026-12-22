// Decision kernel of the DGLZ2 parser (CUDA-first plan, phase 5): the exact
// sequential decision loop of the CPU parser over one block, consuming the
// parallel match finder (find_best_all for the chain matches) and probing the
// REP and lazy candidates on the device.
//
// Mapping: one thread per block, packed one block per lane (32 blocks per
// CTA). The repeat-distance MTF state and the lazy acceptance chain every
// decision to the previous one, so a block is sequential by definition; blocks
// are independent, so packing them into the lanes of a warp uses it fully.
// Splitting the decisions of one block across lanes would need speculation.
// The parallel work of the parser - the chain search - already runs one thread
// per position in find_best_all.
//
// Determinism: every block writes its own token arena in strict token order
// and no state crosses blocks, so the output is the CPU token sequence exactly
// - for the length-based parse.
//
// Limitation: the CPU's cost-aware second pass (CostMode::kAuto together with
// search_all_reps) ranks every non-dominated chain candidate by price, and
// that Pareto front is not part of LzDecideBlock: only the best chain match is
// precomputed. Cost-aware parses therefore keep the length-based decision here
// and the parity tests skip them explicitly; the oracle kernel (lz_parse.cu)
// reproduces them exactly.

#include <cstdint>

#include <cuda_runtime.h>

#include "lz_internal.hpp"

namespace digamma::cuda::detail {
namespace {

constexpr std::uint32_t kMinMatch = 3;  // shortest accepted match (a REP one)

struct Candidate {
    std::uint32_t length = 0;
    std::uint32_t distance = 0;
    int rep_index = -1;
};

// The CPU's length rule: longer wins; on equal length a REP match beats a
// chain match, rep0 is worth one byte against a chain match, and a REP
// candidate never replaces another REP (the earlier index stays).
__device__ bool better_by_length(const Candidate& candidate, const Candidate& current) {
    if (candidate.length != current.length) {
        if (candidate.rep_index == 0 && current.rep_index < 0 &&
            candidate.length + 1 == current.length) {
            return true;
        }
        return candidate.length > current.length;
    }
    return candidate.rep_index >= 0 && current.rep_index < 0;
}

// MatchFinder::match_length: `best_len` is the length already found at
// `position`, the function returns 0 early when it cannot be beaten.
__device__ std::uint32_t measure_match(const std::uint8_t* data, std::uint32_t candidate,
                                       std::uint32_t position, std::uint32_t max_len,
                                       std::uint32_t best_len) {
    if (best_len >= max_len) {
        return 0;
    }
    if (data[candidate + best_len] != data[position + best_len]) {
        return 0;
    }
    std::uint32_t length = 0;
    while (length < max_len && data[candidate + length] == data[position + length]) {
        ++length;
    }
    return length;
}

// Exact port of the parse() decision loop of src/codec/dglz2/parser.cpp for one
// block, with MatchFinder::find_best replaced by the precomputed chain
// matches: at position p the parallel find_best_all used prev[p] as its first
// candidate, which is exactly the chain head the sequential insert_upto(p)
// leaves behind, so the chain match is position-independent of the decisions.
__device__ void decide_block(const LzDecideBlock& block) {
    const std::uint8_t* const data = block.data;
    const std::uint32_t total = block.size;
    const LzChainMatch* const chain = block.chain;
    LzParseToken* const tokens = block.tokens;
    const std::uint32_t capacity = block.token_capacity;

    const auto best_at = [&](const std::uint32_t* reps, std::uint32_t position,
                             Candidate& best) {
        bool have = false;
        if (chain[position].distance != 0) {
            best = Candidate{chain[position].length, chain[position].distance, -1};
            have = true;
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
            // length wins, and rep0 may give up one byte.
            std::uint32_t best_length = have ? best.length : 0;
            if (best_length > 0 && best.rep_index < 0) {
                best_length -= 1;
            }
            const std::uint32_t length =
                measure_match(data, position - distance, position, max_length, best_length);
            if (length < kMinMatch) {
                continue;
            }
            const Candidate candidate{length, distance, static_cast<int>(index)};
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
            if (count + 2 > capacity) {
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
        if (count + 1 > capacity) {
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

}  // namespace

cudaError_t lz_decide_launch(const LzDecideLaunchArgs& args) {
    if (args.block_count == 0) {
        return cudaSuccess;
    }
    // One block per lane: a block's decisions are sequential, different blocks
    // are not.
    constexpr std::uint32_t kThreads = 32;
    const dim3 grid((args.block_count + kThreads - 1) / kThreads);
    lz_decide_kernel<<<grid, kThreads, 0, args.stream>>>(args.blocks, args.block_count);
    return cudaGetLastError();
}

}  // namespace digamma::cuda::detail
