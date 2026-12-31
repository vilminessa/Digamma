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
constexpr std::uint32_t kHashMul = 0x9E3779B1u;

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

__device__ inline std::uint32_t hash4(const std::uint8_t* data, std::uint32_t position,
                                      std::uint32_t hash4_bits) {
    std::uint32_t low = 0;
    for (int index = 0; index < 4; ++index) {
        low |= static_cast<std::uint32_t>(data[position + index]) << (8 * index);
    }
    return (low * kHashMul) >> (32 - hash4_bits);
}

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
    // 4-byte head probe (CPU MatchFinder head4_). Use prev4[position] for
    // precomputed chains, or head4 bucket table for sequential incremental parse.
    const std::uint32_t* head4 = nullptr;
    const std::uint32_t* prev4 = nullptr;
    std::uint32_t hash4_bits = 14;
    std::uint32_t max_chain = 8;
    std::uint32_t nice_len = 32;
    std::uint32_t lazy = 1;
    std::uint32_t max_window = 1u << 24;
    std::uint32_t max_match = 1u << 20;
    bool rep = true;
    bool search_all_reps = false;
    std::uint8_t lit_ctx_bits = 3;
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

        // Probe the chainless 4-byte head first (same as CPU MatchFinder::find_best).
        {
            std::uint32_t h4_candidate = kNil;
            if (params.prev4 != nullptr) {
                h4_candidate = params.prev4[position];
            } else if (params.head4 != nullptr && static_cast<std::size_t>(position) + 4 <= total) {
                h4_candidate = params.head4[hash4(data, position, params.hash4_bits)];
            }
            if (h4_candidate != kNil && h4_candidate < position &&
                position - h4_candidate <= params.max_window) {
                const std::uint32_t length =
                    match_length(data, h4_candidate, position, max_length, best_length);
                if (length > best_length) {
                    best_length = length;
                    best_distance = position - h4_candidate;
                }
            }
            if (best_distance != 0 &&
                (best_length >= params.nice_len || best_length >= max_length)) {
                out_length = best_length;
                out_distance = best_distance;
                return true;
            }
        }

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

        // Probe the chainless 4-byte head first (same as CPU MatchFinder::find_pareto).
        {
            std::uint32_t h4_candidate = kNil;
            if (params.prev4 != nullptr) {
                h4_candidate = params.prev4[position];
            } else if (params.head4 != nullptr && static_cast<std::size_t>(position) + 4 <= total) {
                h4_candidate = params.head4[hash4(data, position, params.hash4_bits)];
            }
            if (h4_candidate != kNil && h4_candidate < position &&
                position - h4_candidate <= params.max_window) {
                const std::uint32_t length =
                    match_length(data, h4_candidate, position, max_length, best_length);
                if (length > best_length) {
                    best_length = length;
                    out[count++] = ChainCandidate{length, position - h4_candidate};
                }
            }
            if (count != 0 && (best_length >= params.nice_len || best_length >= max_length)) {
                return count;
            }
        }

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
        const auto find_rep = [&](std::uint32_t distance) -> int {
            if (!rep_enabled) {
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
                    const int rep_index = find_rep(chain.distance);
                    if (chain.length == kMinMatchEnc && rep_index < 0) {
                        continue;
                    }
                    Candidate candidate{chain.length, chain.distance, rep_index, 0, 0};
                    price_candidate(candidate, *prices, data, position, rep_enabled);
                    if (!have || better_by_price(candidate, best)) {
                        best = candidate;
                        have = true;
                    }
                }
            }
        } else if (has_hash) {
            if (find_best(position, params.max_match, chain_length, chain_distance)) {
                const int rep_index = find_rep(chain_distance);
                // A 4-byte match on a new distance does not pay for its token;
                // keep a REP match and every match longer than kMinMatchEnc.
                if (chain_length > kMinMatchEnc || rep_index >= 0) {
                    best = Candidate{chain_length, chain_distance, rep_index, 0, 0};
                    have = true;
                }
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
            // length wins, and rep0 may give up one byte. The chain search may
            // already have classified `best` as a REP match in the non-priced
            // path, so the comparison floor is lowered whenever a best exists.
            std::uint32_t best_length = have ? best.length : 0;
            if (best_length > 0) {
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

// Windowed optimal DP pass, mirror of parser.cpp::parse_optimal().
// `nodes` has (window_limit + 1) entries, `steps` has window_limit entries.
template <typename Reset, typename ChainHead, typename ChainNext, typename Prepare>
__device__ PassResult parse_optimal_pass(const PassParams& params, const price::Model& prices,
                                         std::uint32_t optimal_window, LzParseToken* tokens,
                                         std::uint32_t capacity, LzDpNode* nodes,
                                         LzOptStep* steps, Reset reset, ChainHead chain_head,
                                         ChainNext next_link, Prepare prepare) {
    const std::uint8_t* const data = params.data;
    const std::uint32_t total = params.total;
    PassResult result;
    if (total == 0) {
        result.count = 0;
        return result;
    }

    std::uint32_t window_limit = optimal_window;
    if (window_limit < 64) {
        window_limit = 64;
    }
    if (window_limit > 65536) {
        window_limit = 65536;
    }

    const auto find_pareto = [&](std::uint32_t position, std::uint32_t max_len,
                                 ChainCandidate* out, std::uint32_t out_size) {
        if (out_size == 0 || static_cast<std::size_t>(position) + 5 > total) {
            return std::uint32_t{0};
        }
        const std::uint32_t max_length = min(total - position, max_len);
        std::uint32_t best_length = kMinMatchEnc - 1;
        std::uint32_t depth = 0;
        std::uint32_t count = 0;

        // Probe the chainless 4-byte head first (same as CPU MatchFinder::find_pareto).
        {
            std::uint32_t h4_candidate = kNil;
            if (params.prev4 != nullptr) {
                h4_candidate = params.prev4[position];
            } else if (params.head4 != nullptr && static_cast<std::size_t>(position) + 4 <= total) {
                h4_candidate = params.head4[hash4(data, position, params.hash4_bits)];
            }
            if (h4_candidate != kNil && h4_candidate < position &&
                position - h4_candidate <= params.max_window) {
                const std::uint32_t length =
                    match_length(data, h4_candidate, position, max_length, best_length);
                if (length > best_length) {
                    best_length = length;
                    out[count++] = ChainCandidate{length, position - h4_candidate};
                }
            }
            if (count != 0 && (best_length >= params.nice_len || best_length >= max_length)) {
                return count;
            }
        }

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
                    out[out_size - 1] = entry;
                }
                if (length >= params.nice_len || length >= max_length) {
                    break;
                }
            }
            candidate = next_link(candidate);
        }
        for (std::uint32_t left = 0, right = count == 0 ? 0 : count - 1; left < right;
             ++left, --right) {
            const ChainCandidate swap = out[left];
            out[left] = out[right];
            out[right] = swap;
        }
        return count;
    };

    auto rep_find = [&](const std::uint32_t reps[4], std::uint32_t distance) -> int {
        for (std::uint32_t index = 0; index < 4; ++index) {
            if (reps[index] == distance) {
                return static_cast<int>(index);
            }
        }
        return -1;
    };
    auto better_step = [](std::int8_t rep_index, std::uint32_t length, std::uint32_t distance,
                          bool match, const LzDpNode& node) -> bool {
        auto rank = [](std::int8_t index) -> std::uint32_t {
            return index >= 0 ? static_cast<std::uint32_t>(index) : 4u;
        };
        if (rank(rep_index) != rank(node.rep_index)) {
            return rank(rep_index) < rank(node.rep_index);
        }
        if (length != node.length) {
            return length > node.length;
        }
        if (distance != node.distance) {
            return distance < node.distance;
        }
        return match && !node.match;
    };
    auto relax_node = [&](std::uint32_t target, std::uint64_t node_price, std::uint64_t run_price,
                          std::uint32_t from, std::uint32_t length, std::uint32_t distance,
                          std::int8_t rep_index, bool match, std::uint32_t run,
                          const std::uint32_t reps[4]) {
        LzDpNode& node = nodes[target];
        const std::uint64_t key = node_price + run_price;
        if (key > node.key) {
            return;
        }
        if (key == node.key && node.price != ~std::uint64_t{0} &&
            !better_step(rep_index, length, distance, match, node)) {
            return;
        }
        node.price = node_price;
        node.key = key;
        node.previous = from;
        node.length = length;
        node.distance = distance;
        node.rep_index = rep_index;
        node.match = match;
        node.run = run;
        node.reps[0] = reps[0];
        node.reps[1] = reps[1];
        node.reps[2] = reps[2];
        node.reps[3] = reps[3];
    };

    reset();

    std::uint32_t reps[4] = {1, 1, 1, 1};
    std::uint32_t pending_run = 0;
    std::uint32_t pending_start = 0;
    std::uint32_t out_count = 0;

    auto emit_literal = [&](std::uint32_t pos, std::uint32_t len) -> bool {
        if (len == 0) {
            return true;
        }
        if (out_count + 1 > capacity) {
            result.failed = true;
            return false;
        }
        tokens[out_count++] = LzParseToken{0, pos, len, 0, -1};
        return true;
    };
    auto emit_match = [&](std::uint32_t pos, std::uint32_t len, std::uint32_t dist,
                          std::int8_t rep_index) -> bool {
        if (out_count + 1 > capacity) {
            result.failed = true;
            return false;
        }
        tokens[out_count++] = LzParseToken{1, pos, len, dist, rep_index};
        return true;
    };

    ChainCandidate front[kMaxFront];

    for (std::uint32_t base = 0; base < total; base += window_limit) {
        const std::uint32_t window = min(window_limit, total - base);
        for (std::uint32_t i = 0; i <= window; ++i) {
            nodes[i] = LzDpNode{};
        }
        nodes[0].price = 0;
        nodes[0].key = pending_run == 0 ? 0 : value_price(prices.ll, pending_run);
        nodes[0].run = pending_run;
        nodes[0].reps[0] = reps[0];
        nodes[0].reps[1] = reps[1];
        nodes[0].reps[2] = reps[2];
        nodes[0].reps[3] = reps[3];

        for (std::uint32_t p = 0; p < window; ++p) {
            const std::uint32_t position = base + p;
            prepare(position);
            const LzDpNode current = nodes[p];
            if (current.price == ~std::uint64_t{0}) {
                continue;
            }
            std::uint32_t max_length = total - position;
            const std::uint32_t window_left = window - p;
            if (window_left < max_length) {
                max_length = window_left;
            }
            if (params.max_match < max_length) {
                max_length = params.max_match;
            }
            const std::uint64_t ll_close = value_price(prices.ll, current.run);

            // Literal.
            {
                const std::uint8_t context = price::literal_context(data, position, prices.ctx_bits);
                const std::uint32_t lit = prices.lit[context][data[position]];
                relax_node(p + 1, current.price + lit, value_price(prices.ll, current.run + 1), p, 1,
                           0, -1, false, current.run + 1, current.reps);
            }

            if (max_length < kMinMatch) {
                continue;
            }

            const bool has_hash = static_cast<std::size_t>(position) + 5 <= total;
            if (has_hash) {
                const std::uint32_t count = find_pareto(position, max_length, front, kMaxFront);
                for (std::uint32_t index = 0; index < count; ++index) {
                    const ChainCandidate& candidate = front[index];
                    if (candidate.length < kMinMatchEnc) {
                        continue;
                    }
                    const int rep_index = params.rep ? rep_find(current.reps, candidate.distance) : -1;
                    if (candidate.length == kMinMatchEnc && rep_index < 0) {
                        continue;
                    }
                    std::uint32_t next_reps[4] = {current.reps[0], current.reps[1], current.reps[2],
                                                   current.reps[3]};
                    if (rep_index >= 0) {
                        const auto slot_index = static_cast<std::uint32_t>(rep_index);
                        const std::uint32_t chosen = next_reps[slot_index];
                        for (std::uint32_t slot = slot_index; slot > 0; --slot) {
                            next_reps[slot] = next_reps[slot - 1];
                        }
                        next_reps[0] = chosen;
                    } else {
                        for (std::uint32_t slot = 3; slot > 0; --slot) {
                            next_reps[slot] = next_reps[slot - 1];
                        }
                        next_reps[0] = candidate.distance;
                    }
                    const std::uint64_t price =
                        current.price + ll_close +
                        price::match_price(prices, candidate.length, candidate.distance, rep_index,
                                           params.rep);
                    relax_node(p + candidate.length, price, 0, p, candidate.length, candidate.distance,
                               static_cast<std::int8_t>(rep_index), true, 0, next_reps);
                }
            }

            if (params.rep) {
                const std::uint32_t rep_limit = params.search_all_reps ? 4u : 1u;
                for (std::uint32_t index = 0; index < rep_limit; ++index) {
                    const std::uint32_t distance = current.reps[index];
                    if (distance == 0 || distance > position || distance > params.max_window) {
                        continue;
                    }
                    bool duplicate = false;
                    for (std::uint32_t earlier = 0; earlier < index; ++earlier) {
                        if (current.reps[earlier] == distance) {
                            duplicate = true;
                            break;
                        }
                    }
                    if (duplicate) {
                        continue;
                    }
                    // REP match length: probe from position-distance.
                    const std::uint32_t length = match_length(data, position - distance, position,
                                                             max_length, 0);
                    if (length < kMinMatch) {
                        continue;
                    }
                    std::uint32_t next_reps[4] = {current.reps[0], current.reps[1], current.reps[2],
                                                   current.reps[3]};
                    const std::uint32_t chosen = next_reps[index];
                    for (std::uint32_t slot = index; slot > 0; --slot) {
                        next_reps[slot] = next_reps[slot - 1];
                    }
                    next_reps[0] = chosen;
                    const std::uint64_t prefix = current.price + ll_close + prices.rep[index];
                    for (std::uint32_t candidate_length = kMinMatch; candidate_length <= length;
                         ++candidate_length) {
                        if (candidate_length > 8 && candidate_length != length) {
                            continue;
                        }
                        const std::uint64_t price =
                            prefix + value_price(prices.ml, candidate_length - kMinMatch);
                        relax_node(p + candidate_length, price, 0, p, candidate_length, distance,
                                   static_cast<std::int8_t>(index), true, 0, next_reps);
                    }
                }
            }
        }

        // Commit window: backtrack.
        const LzDpNode& last = nodes[window];
        std::uint32_t step_count = 0;
        std::uint32_t cursor = window;
        while (cursor != 0) {
            const LzDpNode& node = nodes[cursor];
            steps[step_count].previous = node.previous;
            steps[step_count].length = node.length;
            steps[step_count].distance = node.distance;
            steps[step_count].rep_index = node.rep_index;
            steps[step_count].match = node.match;
            ++step_count;
            cursor = node.previous;
        }
        // Reverse steps in place.
        for (std::uint32_t left = 0, right = step_count == 0 ? 0 : step_count - 1; left < right;
             ++left, --right) {
            const LzOptStep tmp = steps[left];
            steps[left] = steps[right];
            steps[right] = tmp;
        }

        std::uint32_t position = base;
        for (std::uint32_t si = 0; si < step_count; ++si) {
            const LzOptStep& step = steps[si];
            if (!step.match) {
                ++pending_run;
                ++position;
                continue;
            }
            // Flush pending literal run (possibly empty) before match.
            if (!emit_literal(pending_start, pending_run)) {
                return result;
            }
            if (!emit_match(position, step.length, step.distance, step.rep_index)) {
                return result;
            }
            position += step.length;
            pending_run = 0;
            pending_start = position;
        }
        reps[0] = last.reps[0];
        reps[1] = last.reps[1];
        reps[2] = last.reps[2];
        reps[3] = last.reps[3];
        if (pending_run == 0) {
            pending_start = base + window;
        }
    }

    if (pending_run > 0) {
        if (!emit_literal(pending_start, pending_run)) {
            return result;
        }
    }
    result.count = out_count;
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
    build_prices(tokens, result.count, params.data, prices, histograms, params.lit_ctx_bits);
    const std::uint64_t best_price =
        token_price(tokens, result.count, params.data, prices, params.rep);

    result =
        run_pass(params, &prices, tokens, capacity, reset, chain_head, next_link, prepare);
    if (result.failed) {
        return result;
    }
    build_prices(tokens, result.count, params.data, prices, histograms, params.lit_ctx_bits);
    const std::uint64_t price =
        token_price(tokens, result.count, params.data, prices, params.rep);
    if (price < best_price) {
        return result;
    }
    // Ties keep the earlier candidate: regenerate the first pass.
    return run_pass(params, nullptr, tokens, capacity, reset, chain_head, next_link, prepare);
}

}  // namespace digamma::cuda::detail::lzpass
