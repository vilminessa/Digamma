#pragma once

// Shared parse pass of the DGLZ2 parser: the CUDA mirror of
// src/codec/dglz2/parser.cpp, used by both the oracle kernel (lz_parse.cu) and
// the decision kernel (lz_decide.cu). The price model itself lives in
// digamma/codec/detail/dglz2/price_model.hpp, shared with the CPU parser.
//
// The pass is generic over its chain source: `chain_head(position)` returns the
// first candidate of the hash chain at a position (the bucket head after the
// sequential insert_upto), `next_link(candidate)` the next link of that chain,
// `prepare(position)` inserts what the sequential match finder would insert
// before searching there (a no-op when the chains are precomputed), and
// `reset()` starts a pass with fresh chains.

#include <cstddef>
#include <cstdint>

#include "digamma/codec/detail/dglz2/price_model.hpp"
#include "lz_internal.hpp"

namespace digamma::cuda::detail::lzpass {

constexpr std::uint32_t kNil = 0xFFFFFFFFu;
constexpr std::uint32_t kMinMatchEnc = 4;  // shortest chain match
constexpr std::uint32_t kMaxFront = 16;    // MatchFinder::find_pareto buffer

using price::better_by_length;
using price::better_by_price;
using price::build_prices;
using price::Candidate;
using price::Histograms;
using price::kMinMatch;
using price::price_candidate;
using price::token_price;
using price::value_price;

using PriceModel = price::Model;

struct ChainCandidate {
    std::uint32_t length = 0;
    std::uint32_t distance = 0;
};

// MatchFinder::match_length: `best_len` is the length already found at
// `position`, the function returns 0 early when it cannot be beaten.
__device__ inline std::uint32_t match_length(const std::uint8_t* data,
                                             std::uint32_t candidate,
                                             std::uint32_t position,
                                             std::uint32_t max_len,
                                             std::uint32_t best_len) {
    if (best_len >= max_len) {
        return 0;  // cannot beat the current best
    }
    // Cheap reject: the match would have to extend past best_len.
    if (data[candidate + best_len] != data[position + best_len]) {
        return 0;
    }
    std::uint32_t length = 0;
    while (length < max_len && data[candidate + length] == data[position + length]) {
        ++length;
    }
    return length;
}

// The parameters of one pass, the common subset of LzParseBlock and
// LzDecideBlock.
struct PassParams {
    const std::uint8_t* data = nullptr;
    std::uint32_t total = 0;
    std::uint32_t max_chain = 8;
    std::uint32_t nice_len = 32;
    std::uint32_t lazy = 1;
    std::uint32_t max_window = 1u << 24;
    std::uint32_t max_match = 1u << 20;
    bool rep = true;
    bool search_all_reps = false;
};

struct PassResult {
    std::uint32_t count = 0;
    bool failed = false;  // token arena overflow
};

// One greedy + lazy pass, exactly parse_pass() of the CPU parser.
template <typename Reset, typename ChainHead, typename ChainNext, typename Prepare>
__device__ PassResult run_pass(const PassParams& params, const price::Model* prices,
                               LzParseToken* tokens, std::uint32_t capacity, Reset reset,
                               ChainHead chain_head, ChainNext next_link, Prepare prepare) {
    const std::uint8_t* const data = params.data;
    const std::uint32_t total = params.total;
    const bool rep_enabled = params.rep;
    const bool cost_aware = prices != nullptr;

    reset();

    const auto find_best = [&](std::uint32_t position, std::uint32_t max_len,
                               std::uint32_t& out_length, std::uint32_t& out_distance) {
        if (static_cast<std::size_t>(position) + 5 > total) {
            return false;
        }
        const std::uint32_t max_length = min(total - position, max_len);
        std::uint32_t best_length = kMinMatchEnc - 1;
        std::uint32_t best_distance = 0;
        std::uint32_t depth = 0;
        std::uint32_t candidate = chain_head(position);
        while (candidate != kNil && depth < params.max_chain) {
            const std::uint32_t distance = position - candidate;
            if (distance > params.max_window) {
                break;  // the chain only gets older: every later distance is larger
            }
            ++depth;
            const std::uint32_t length =
                match_length(data, candidate, position, max_length, best_length);
            if (length > best_length) {
                best_length = length;
                best_distance = distance;
                if (length >= params.nice_len || length >= max_length) {
                    break;
                }
            }
            candidate = next_link(candidate);
        }
        if (best_distance == 0) {
            return false;
        }
        out_length = best_length;
        out_distance = best_distance;
        return true;
    };

    // The Pareto front of the chain walk: every non-dominated (length,
    // distance) pair, written shortest-first like the CPU buffer and then
    // reversed (the caller consumes it longest-first).
    const auto find_pareto = [&](std::uint32_t position, std::uint32_t max_len,
                                 ChainCandidate* out, std::uint32_t out_size) {
        if (out_size == 0 || static_cast<std::size_t>(position) + 5 > total) {
            return std::uint32_t{0};
        }
        const std::uint32_t max_length = min(total - position, max_len);
        std::uint32_t best_length = kMinMatchEnc - 1;
        std::uint32_t depth = 0;
        std::uint32_t count = 0;
        std::uint32_t candidate = chain_head(position);
        while (candidate != kNil && depth < params.max_chain) {
            const std::uint32_t distance = position - candidate;
            if (distance > params.max_window) {
                break;
            }
            ++depth;
            const std::uint32_t length =
                match_length(data, candidate, position, max_length, best_length);
            if (length > best_length) {
                best_length = length;
                const ChainCandidate entry{length, distance};
                if (count < out_size) {
                    out[count++] = entry;
                } else {
                    // The front is longer than the caller's buffer: keep the
                    // longest match and the shortest ones already stored.
                    out[out_size - 1] = entry;
                }
                if (length >= params.nice_len || length >= max_length) {
                    break;
                }
            }
            candidate = next_link(candidate);
        }
        // Collected shortest-first; the caller wants decreasing lengths.
        for (std::uint32_t left = 0, right = count == 0 ? 0 : count - 1; left < right;
             ++left, --right) {
            const ChainCandidate swap = out[left];
            out[left] = out[right];
            out[right] = swap;
        }
        return count;
    };

    // Best match at `position`, ranked by length (or by price when `prices` is
    // set), exactly like parser.cpp's best_at.
    const auto best_at = [&](const std::uint32_t* reps, std::uint32_t position,
                             Candidate& best) {
        bool have = false;
        std::uint32_t chain_length = 0;
        std::uint32_t chain_distance = 0;
        const bool has_hash = static_cast<std::size_t>(position) + 5 <= total;
        if (cost_aware) {
            if (has_hash) {
                ChainCandidate front[kMaxFront];
                const std::uint32_t count =
                    find_pareto(position, params.max_match, front, kMaxFront);
                for (std::uint32_t index = 0; index < count; ++index) {
                    const ChainCandidate& chain = front[index];
                    if (chain.length < kMinMatchEnc) {
                        continue;
                    }
                    Candidate candidate{chain.length, chain.distance, -1, 0, 0};
                    price_candidate(candidate, *prices, data, position, rep_enabled);
                    if (!have || better_by_price(candidate, best)) {
                        best = candidate;
                        have = true;
                    }
                }
            }
        } else if (has_hash) {
            if (find_best(position, params.max_match, chain_length, chain_distance)) {
                best = Candidate{chain_length, chain_distance, -1, 0, 0};
                have = true;
            }
        }
        if (!rep_enabled) {
            return have;
        }
        const std::uint32_t max_length = min(total - position, params.max_match);
        const std::uint32_t rep_limit = params.search_all_reps ? 4u : 1u;
        for (std::uint32_t index = 0; index < rep_limit; ++index) {
            const std::uint32_t distance = reps[index];
            if (distance == 0 || distance > position || distance > params.max_window) {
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
            // length wins, and rep0 may give up one byte. With prices every
            // candidate of the same length is worth measuring.
            std::uint32_t best_length = have ? best.length : 0;
            if (best_length > 0 && (cost_aware || best.rep_index < 0)) {
                best_length -= 1;
            }
            const std::uint32_t length =
                match_length(data, position - distance, position, max_length, best_length);
            if (length < kMinMatch) {
                continue;
            }
            Candidate candidate{length, distance, static_cast<int>(index), 0, 0};
            if (cost_aware) {
                price_candidate(candidate, *prices, data, position, rep_enabled);
                if (!have || better_by_price(candidate, best)) {
                    best = candidate;
                    have = true;
                }
            } else if (!have || better_by_length(candidate, best)) {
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
    PassResult result;
    while (position < total) {
        prepare(position);
        Candidate match;
        bool have_match = best_at(reps, position, match);

        std::uint32_t budget = params.lazy;
        while (have_match && match.length < params.nice_len && budget > 0 &&
               position + 1 < total) {
            --budget;
            prepare(position + 1);
            Candidate next;
            const bool have_next = best_at(reps, position + 1, next);
            const bool advance =
                have_next &&
                (cost_aware ? next.gain > match.gain : next.length > match.length);
            if (advance) {
                ++position;
                match = next;
            } else {
                break;
            }
        }

        if (have_match) {
            if (capacity < 2 || capacity - count < 2) {
                result.failed = true;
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
    if (!result.failed && literal_start < total) {
        if (capacity < 1 || capacity - count < 1) {
            result.failed = true;
        } else {
            tokens[count++] = LzParseToken{0, literal_start, total - literal_start, 0, -1};
        }
    }
    result.count = result.failed ? 0u : count;
    return result;
}

// Mirror of dglz2::parse() without the optimal DP: the length-based pass, and
// for the max preset (search_all_reps, CostMode::kAuto) the priced pass scored
// against the first one.
template <typename Reset, typename ChainHead, typename ChainNext, typename Prepare>
__device__ PassResult parse_with_prices(const PassParams& params, LzParseToken* tokens,
                                        std::uint32_t capacity, price::Model& prices,
                                        Histograms& histograms, Reset reset,
                                        ChainHead chain_head, ChainNext next_link,
                                        Prepare prepare) {
    PassResult result =
        run_pass(params, nullptr, tokens, capacity, reset, chain_head, next_link, prepare);
    if (result.failed || !params.search_all_reps || params.total == 0) {
        return result;
    }
    build_prices(tokens, result.count, params.data, prices, histograms);
    const std::uint64_t best_price =
        token_price(tokens, result.count, params.data, prices, params.rep);

    result =
        run_pass(params, &prices, tokens, capacity, reset, chain_head, next_link, prepare);
    if (result.failed) {
        return result;
    }
    build_prices(tokens, result.count, params.data, prices, histograms);
    const std::uint64_t price =
        token_price(tokens, result.count, params.data, prices, params.rep);
    if (price < best_price) {
        return result;
    }
    // Ties keep the earlier candidate: regenerate the first pass.
    return run_pass(params, nullptr, tokens, capacity, reset, chain_head, next_link, prepare);
}

}  // namespace digamma::cuda::detail::lzpass
