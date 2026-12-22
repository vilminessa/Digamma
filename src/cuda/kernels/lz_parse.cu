// GPU port of the DGLZ2 MatchFinder + parse(), one thread per block (phase-1
// oracle). The sequential CPU algorithm is reproduced exactly - including the
// cost-aware second pass of the max preset - and the parity tests compare every
// token field against the CPU parser.
//
// Not ported: the optimal DP (ParseMode::kOptimal). ParseParams carries no
// cost/parse mode, so the kernel mirrors the only combination production uses:
// CostMode::kAuto (the priced pass exactly when search_all_reps is set) with
// ParseMode::kGreedy.
//
// The price model is the CPU one, bit for bit: 16 * -log2(p) in 1/16 bit units
// derived from the symbol histograms of a parse. Prices live in shared memory
// (one thread per block works, the whole block's shared memory is free).

#include <cstdint>

#include <cuda_runtime.h>

#include "lz_internal.hpp"

namespace digamma::cuda::detail {
namespace {

constexpr std::uint32_t kNil = 0xFFFFFFFFu;
constexpr std::uint32_t kMinMatch = 3;     // shortest accepted match (a REP one)
constexpr std::uint32_t kMinMatchEnc = 4;  // shortest chain match

// --- price model (mirror of parser.cpp) -------------------------------------

constexpr std::size_t kPriceContexts = 8;  // 2^3 LIT contexts
constexpr std::uint32_t kPriceScaleBits = 12;
constexpr std::uint32_t kPriceScale = 1u << kPriceScaleBits;
constexpr std::uint32_t kMaxFront = 16;  // MatchFinder::find_pareto buffer

struct Candidate {
    std::uint32_t length = 0;
    std::uint32_t distance = 0;
    int rep_index = -1;
    // Cost-aware fields, 1/16 bit units: the price of the match itself and
    // the gain over coding the same span as literals.
    std::uint32_t price = 0;
    std::int64_t gain = 0;
};

struct ChainCandidate {
    std::uint32_t length = 0;
    std::uint32_t distance = 0;
};

struct PriceModel {
    std::uint32_t lit[kPriceContexts][256];
    std::uint32_t ll[256];
    std::uint32_t ml[256];
    std::uint32_t rep[5];
    std::uint32_t distance[3][256];
    std::uint32_t literal_average;
};

struct Histograms {
    std::uint64_t lit[kPriceContexts][256];
    std::uint64_t ll[256];
    std::uint64_t ml[256];
    std::uint64_t rep[5];
    std::uint64_t distance[3][256];
};

// 16 * log2(1 + i/16) for i = 0..16, rounded and monotone.
__device__ std::uint32_t log2_fraction(std::uint32_t index) {
    const std::uint32_t table[17] = {0,  1,  3,  4,  5,  6,  7,  8, 9,
                                    10, 11, 12, 13, 14, 15, 15, 16};
    return table[index];
}

__device__ std::uint32_t bit_width(std::uint32_t value) {
    std::uint32_t width = 0;
    while (value != 0) {
        ++width;
        value >>= 1;
    }
    return width;
}

// 16 * log2(value), value >= 1, truncated to 1/16 bit: the integer part from
// the bit width, the fraction from linear interpolation of log2_fraction.
__device__ std::uint32_t log2_fixed16(std::uint32_t value) {
    const std::uint32_t msb = bit_width(value) - 1;
    std::uint32_t fraction = 0;
    if (msb > 0) {
        const std::uint32_t remainder = value - (1u << msb);
        const std::uint32_t shifted = remainder << 4;
        const std::uint32_t index = shifted >> msb;
        const std::uint32_t rest = shifted & ((1u << msb) - 1);
        fraction = log2_fraction(index);
        fraction += ((log2_fraction(index + 1) - log2_fraction(index)) * rest) >> msb;
    }
    return (msb << 4) + fraction;
}

__device__ std::uint32_t symbol_price(std::uint32_t frequency) {
    return (kPriceScaleBits << 4) - log2_fixed16(frequency);
}

// Turns one histogram into a price per symbol. Absent symbols get the price of
// frequency 1 (the most expensive real symbol).
__device__ void fill_prices(const std::uint64_t* histogram, std::uint32_t* prices,
                            std::uint32_t count) {
    std::uint64_t total = 0;
    for (std::uint32_t symbol = 0; symbol < count; ++symbol) {
        total += histogram[symbol];
    }
    for (std::uint32_t symbol = 0; symbol < count; ++symbol) {
        std::uint64_t frequency = 0;
        if (histogram[symbol] != 0 && total != 0) {
            frequency = histogram[symbol] * kPriceScale / total;
            if (frequency == 0) {
                frequency = 1;
            }
            if (frequency > kPriceScale) {
                frequency = kPriceScale;
            }
        }
        prices[symbol] = symbol_price(frequency == 0 ? 1 : static_cast<std::uint32_t>(frequency));
    }
}

// Mirrors the LL/ML value coding: one byte below 255, else 0xFF plus the
// canonical LEB128 of (value - 255).
__device__ void append_value_histogram(std::uint64_t* histogram, std::uint32_t value) {
    if (value < 255) {
        ++histogram[value];
        return;
    }
    ++histogram[255];
    std::uint32_t rest = value - 255;
    while (rest >= 0x80) {
        ++histogram[(rest & 0x7Fu) | 0x80u];
        rest >>= 7;
    }
    ++histogram[rest];
}

// Context of the literal at `position`: the high 3 bits of the previous
// literal, like the LIT encoder with the default lit_ctx_bits.
__device__ std::uint8_t literal_context(const std::uint8_t* data, std::uint32_t position) {
    if (position == 0) {
        return 0;
    }
    return static_cast<std::uint8_t>(data[position - 1] >> 5);
}

__device__ void zero_histograms(Histograms& histograms) {
    for (std::size_t context = 0; context < kPriceContexts; ++context) {
        for (std::size_t symbol = 0; symbol < 256; ++symbol) {
            histograms.lit[context][symbol] = 0;
        }
    }
    for (std::size_t symbol = 0; symbol < 256; ++symbol) {
        histograms.ll[symbol] = 0;
        histograms.ml[symbol] = 0;
    }
    for (std::size_t index = 0; index < 5; ++index) {
        histograms.rep[index] = 0;
    }
    for (std::size_t byte = 0; byte < 3; ++byte) {
        for (std::size_t symbol = 0; symbol < 256; ++symbol) {
            histograms.distance[byte][symbol] = 0;
        }
    }
}

// Histograms of a token sequence, then the prices of those histograms.
__device__ void build_prices(const LzParseToken* tokens, std::uint32_t count,
                             const std::uint8_t* data, PriceModel& prices,
                             Histograms& histograms) {
    zero_histograms(histograms);

    std::uint8_t previous = 0;
    for (std::uint32_t index = 0; index < count; ++index) {
        const LzParseToken& token = tokens[index];
        if (token.kind == 0) {
            for (std::uint32_t offset = 0; offset < token.length; ++offset) {
                const std::uint8_t value = data[token.position + offset];
                ++histograms.lit[static_cast<std::size_t>(previous >> 5)][value];
                previous = value;
            }
            append_value_histogram(histograms.ll, token.length);
        } else {
            append_value_histogram(histograms.ml, token.length - kMinMatch);
            if (token.rep_index >= 0) {
                ++histograms.rep[static_cast<std::size_t>(token.rep_index)];
            } else {
                ++histograms.rep[4];  // the REP stream writes 4 for a new distance
                const std::uint32_t dcode = token.distance - 1;
                ++histograms.distance[0][dcode & 0xFFu];
                ++histograms.distance[1][(dcode >> 8) & 0xFFu];
                ++histograms.distance[2][(dcode >> 16) & 0xFFu];
            }
        }
    }

    std::uint64_t literals = 0;
    for (std::size_t context = 0; context < kPriceContexts; ++context) {
        fill_prices(histograms.lit[context], prices.lit[context], 256);
        for (std::size_t symbol = 0; symbol < 256; ++symbol) {
            literals += histograms.lit[context][symbol];
        }
    }
    // Weighted average literal price over the actual occurrences.
    std::uint64_t weighted = 0;
    for (std::size_t context = 0; context < kPriceContexts; ++context) {
        for (std::size_t symbol = 0; symbol < 256; ++symbol) {
            weighted += histograms.lit[context][symbol] * prices.lit[context][symbol];
        }
    }
    const std::uint64_t average = literals == 0 ? 1 : weighted / literals;
    prices.literal_average =
        static_cast<std::uint32_t>(average < 1 ? 1 : average);
    fill_prices(histograms.ll, prices.ll, 256);
    fill_prices(histograms.ml, prices.ml, 256);
    fill_prices(histograms.rep, prices.rep, 5);
    for (std::size_t index = 0; index < 3; ++index) {
        fill_prices(histograms.distance[index], prices.distance[index], 256);
    }
}

// Price of a value written to the LL/ML stream.
__device__ std::uint32_t value_price(const std::uint32_t* prices, std::uint32_t value) {
    if (value < 255) {
        return prices[value];
    }
    std::uint32_t price = prices[255];
    std::uint32_t rest = value - 255;
    while (rest >= 0x80) {
        price += prices[(rest & 0x7Fu) | 0x80u];
        rest >>= 7;
    }
    return price + prices[rest];
}

// Price of a match token: ML value plus the REP code or the three D bytes.
__device__ std::uint32_t match_price(const PriceModel& prices, std::uint32_t length,
                                     std::uint32_t distance, int rep_index, bool rep) {
    std::uint32_t price = value_price(prices.ml, length - kMinMatch);
    if (rep_index >= 0) {
        price += prices.rep[static_cast<std::size_t>(rep_index)];
    } else {
        if (rep) {
            price += prices.rep[4];
        }
        const std::uint32_t dcode = distance - 1;
        price += prices.distance[0][dcode & 0xFFu] +
                 prices.distance[1][(dcode >> 8) & 0xFFu] +
                 prices.distance[2][(dcode >> 16) & 0xFFu];
    }
    return price;
}

// Price of coding [position, position + length) as literals: the first byte
// uses its real LIT context, the rest the block's average literal price.
__device__ std::uint32_t literal_price(const PriceModel& prices, const std::uint8_t* data,
                                       std::uint32_t position, std::uint32_t length) {
    if (length == 0) {
        return 0;
    }
    const std::uint8_t context = literal_context(data, position);
    const std::uint32_t first = prices.lit[context][data[position]];
    return first + (length - 1) * prices.literal_average;
}

__device__ void price_candidate(Candidate& candidate, const PriceModel& prices,
                                const std::uint8_t* data, std::uint32_t position, bool rep) {
    candidate.price = match_price(prices, candidate.length, candidate.distance,
                                  candidate.rep_index, rep);
    candidate.gain =
        static_cast<std::int64_t>(literal_price(prices, data, position, candidate.length)) -
        static_cast<std::int64_t>(candidate.price);
}

// Modelled payload size of a whole token sequence under `prices`.
__device__ std::uint64_t token_price(const LzParseToken* tokens, std::uint32_t count,
                                     const std::uint8_t* data, const PriceModel& prices,
                                     bool rep) {
    std::uint64_t price = 0;
    std::uint8_t previous = 0;
    for (std::uint32_t index = 0; index < count; ++index) {
        const LzParseToken& token = tokens[index];
        if (token.kind == 0) {
            price += value_price(prices.ll, token.length);
            for (std::uint32_t offset = 0; offset < token.length; ++offset) {
                const std::uint8_t value = data[token.position + offset];
                price += prices.lit[static_cast<std::size_t>(previous >> 5)][value];
                previous = value;
            }
        } else {
            price += match_price(prices, token.length, token.distance, token.rep_index, rep);
        }
    }
    return price;
}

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

// Deterministic price order: more gain first, then the longer match, then the
// cheaper REP rank (rep0..rep3 before a new distance), then the smaller
// distance.
__device__ bool better_by_price(const Candidate& candidate, const Candidate& current) {
    if (candidate.gain != current.gain) {
        return candidate.gain > current.gain;
    }
    if (candidate.length != current.length) {
        return candidate.length > current.length;
    }
    const auto rank = [](int rep_index) {
        return rep_index >= 0 ? static_cast<std::uint32_t>(rep_index) : 4u;
    };
    if (rank(candidate.rep_index) != rank(current.rep_index)) {
        return rank(candidate.rep_index) < rank(current.rep_index);
    }
    return candidate.distance < current.distance;
}

// --- match finder + parse (mirror of MatchFinder + parse_pass) ---------------

__device__ std::uint32_t match_length(const std::uint8_t* data, std::uint32_t candidate,
                                      std::uint32_t position, std::uint32_t max_len,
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

// One greedy + lazy pass. `prices` selects the cost-aware decisions; the hash
// chains start empty like a fresh CPU MatchFinder.
__device__ std::uint32_t run_pass(const LzParseBlock& block, const PriceModel* prices,
                                  LzParseToken* tokens, bool& failed) {
    const std::uint8_t* const data = block.data;
    const std::uint32_t total = block.size;
    std::uint32_t* const head = block.head;
    std::uint32_t* const prev = block.prev;
    const std::uint32_t capacity = block.token_capacity;
    const bool rep_enabled = block.rep != 0;
    const bool cost_aware = prices != nullptr;

    // A fresh head table per pass, like the CPU MatchFinder's constructor.
    // prev[] needs no reset: every position it is read at was inserted in this
    // pass and therefore overwritten.
    for (std::uint32_t bucket = 0; bucket < (1u << block.hash_bits); ++bucket) {
        head[bucket] = kNil;
    }

    const auto hash5 = [&](std::uint32_t position) {
        std::uint32_t low = 0;
        for (int index = 0; index < 4; ++index) {
            low |= static_cast<std::uint32_t>(data[position + index]) << (8 * index);
        }
        const std::uint32_t high = data[position + 4];
        const std::uint32_t mixed = (low * 0x9E3779B1u) ^ (high * 0x85EBCA77u);
        return mixed >> (32 - block.hash_bits);
    };

    std::uint32_t inserted = 0;
    const auto insert_upto = [&](std::uint32_t position) {
        const std::uint32_t limit = position > total ? total : position;
        while (inserted < limit) {
            const std::uint32_t current = inserted++;
            if (static_cast<std::size_t>(current) + 5 > total) {
                continue;  // no full 5-byte hash near the end, but still inserted
            }
            const std::uint32_t hash = hash5(current);
            prev[current] = head[hash];
            head[hash] = current;
        }
    };

    const auto find_best = [&](std::uint32_t position, std::uint32_t max_len,
                               std::uint32_t& out_length, std::uint32_t& out_distance) {
        if (static_cast<std::size_t>(position) + 5 > total) {
            return false;
        }
        const std::uint32_t max_length = min(total - position, max_len);
        std::uint32_t best_length = kMinMatchEnc - 1;
        std::uint32_t best_distance = 0;
        std::uint32_t depth = 0;
        std::uint32_t candidate = head[hash5(position)];
        while (candidate != kNil && depth < block.max_chain) {
            const std::uint32_t distance = position - candidate;
            if (distance > block.max_window) {
                break;  // the chain only gets older: every later distance is larger
            }
            ++depth;
            const std::uint32_t length =
                match_length(data, candidate, position, max_length, best_length);
            if (length > best_length) {
                best_length = length;
                best_distance = distance;
                if (length >= block.nice_len || length >= max_length) {
                    break;
                }
            }
            candidate = prev[candidate];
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
        std::uint32_t candidate = head[hash5(position)];
        while (candidate != kNil && depth < block.max_chain) {
            const std::uint32_t distance = position - candidate;
            if (distance > block.max_window) {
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
                if (length >= block.nice_len || length >= max_length) {
                    break;
                }
            }
            candidate = prev[candidate];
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

    // Best match at `position`, ranked by length (or by price when
    // `prices` is set), exactly like parser.cpp's best_at.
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
                    find_pareto(position, block.max_match, front, kMaxFront);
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
            if (find_best(position, block.max_match, chain_length, chain_distance)) {
                best = Candidate{chain_length, chain_distance, -1, 0, 0};
                have = true;
            }
        }
        if (!rep_enabled) {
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
    failed = false;
    while (position < total) {
        insert_upto(position);
        Candidate match;
        bool have_match = best_at(reps, position, match);

        std::uint32_t budget = block.lazy;
        while (have_match && match.length < block.nice_len && budget > 0 &&
               position + 1 < total) {
            --budget;
            insert_upto(position + 1);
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
    return failed ? 0u : count;
}

// Mirror of dglz2::parse() without the optimal DP: the length-based pass, and
// for the max preset (search_all_reps, CostMode::kAuto) the priced pass scored
// against the first one.
__device__ void parse_block(const LzParseBlock& block, PriceModel& prices,
                            Histograms& histograms) {
    LzParseToken* const tokens = block.tokens;
    bool failed = false;
    std::uint32_t count = run_pass(block, nullptr, tokens, failed);
    if (failed || block.search_all_reps == 0 || block.size == 0) {
        block.token_count[0] = failed ? 0u : count;
        block.error[0] = failed ? 1u : 0u;
        return;
    }
    const bool rep = block.rep != 0;

    build_prices(tokens, count, block.data, prices, histograms);
    const std::uint64_t best_price = token_price(tokens, count, block.data, prices, rep);

    const std::uint32_t priced_count = run_pass(block, &prices, tokens, failed);
    if (failed) {
        block.token_count[0] = 0u;
        block.error[0] = 1u;
        return;
    }
    build_prices(tokens, priced_count, block.data, prices, histograms);
    const std::uint64_t price = token_price(tokens, priced_count, block.data, prices, rep);
    if (price < best_price) {
        count = priced_count;
    } else {
        // Ties keep the earlier candidate: regenerate the first pass.
        count = run_pass(block, nullptr, tokens, failed);
    }
    block.token_count[0] = failed ? 0u : count;
    block.error[0] = failed ? 1u : 0u;
}

__global__ void lz_parse_kernel(const LzParseBlock* __restrict__ blocks) {
    // Shared memory holds the price model and its histograms: one thread per
    // block means the whole block's shared memory is free.
    __shared__ PriceModel prices;
    __shared__ Histograms histograms;
    if (threadIdx.x != 0) {
        return;  // phase 1: one thread per block
    }
    parse_block(blocks[blockIdx.x], prices, histograms);
}

}  // namespace

cudaError_t lz_parse_launch(const LzParseLaunchArgs& args) {
    if (args.block_count == 0) {
        return cudaSuccess;  // nothing to launch; the host already handles this
    }
    lz_parse_kernel<<<args.block_count, 1, 0, args.stream>>>(args.blocks);
    return cudaGetLastError();
}

}  // namespace digamma::cuda::detail
