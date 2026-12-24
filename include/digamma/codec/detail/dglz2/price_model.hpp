#pragma once

// Price model of the DGLZ2 parser, shared by the CPU parser (parser.cpp) and
// the CUDA kernels (src/cuda/kernels/lz_pass.cuh): 16 * -log2(p) in 1/16 bit
// units from symbol histograms, the candidate ranking rules and the
// token-stream loops. Keeping one copy means the GPU mirror cannot drift from
// the CPU reference without a test going red.
//
// Plain arrays and pointers only (no std::span/std::array): the same code is
// compiled by nvcc for the device. DIGAMMA_PRICE_FN carries the execution-space
// qualifiers - __host__ __device__ under nvcc, nothing for a plain C++ build.

#include <cstddef>
#include <cstdint>

#if defined(__CUDACC__)
#define DIGAMMA_PRICE_FN __host__ __device__ inline
#else
#define DIGAMMA_PRICE_FN inline
#endif

namespace digamma::price {

constexpr std::uint32_t kMinMatch = 3;  // mirrors lz::kMinMatch

constexpr std::size_t kContexts = 8;  // 2^3 LIT contexts
constexpr std::uint32_t kScaleBits = 12;
constexpr std::uint32_t kScale = 1u << kScaleBits;

struct Candidate {
    std::uint32_t length = 0;
    std::uint32_t distance = 0;
    int rep_index = -1;
    // Cost-aware fields, 1/16 bit units: the price of the match itself and
    // the gain over coding the same span as literals.
    std::uint32_t price = 0;
    std::int64_t gain = 0;
};

struct Model {
    std::uint32_t lit[kContexts][256];
    std::uint32_t ll[256];
    std::uint32_t ml[256];
    std::uint32_t rep[5];
    std::uint32_t distance[3][256];
    std::uint32_t literal_average;
};

struct Histograms {
    std::uint64_t lit[kContexts][256];
    std::uint64_t ll[256];
    std::uint64_t ml[256];
    std::uint64_t rep[5];
    std::uint64_t distance[3][256];
};

// 16 * log2(1 + i/16) for i = 0..16, rounded and monotone.
DIGAMMA_PRICE_FN std::uint32_t log2_fraction(std::uint32_t index) {
    const std::uint32_t table[17] = {0,  1,  3,  4,  5,  6,  7,  8, 9,
                                    10, 11, 12, 13, 14, 15, 15, 16};
    return table[index];
}

DIGAMMA_PRICE_FN std::uint32_t bit_width(std::uint32_t value) {
    std::uint32_t width = 0;
    while (value != 0) {
        ++width;
        value >>= 1;
    }
    return width;
}

// 16 * log2(value), value >= 1, truncated to 1/16 bit: the integer part from
// the bit width, the fraction from linear interpolation of log2_fraction.
DIGAMMA_PRICE_FN std::uint32_t log2_fixed16(std::uint32_t value) {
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

DIGAMMA_PRICE_FN std::uint32_t symbol_price(std::uint32_t frequency) {
    return (kScaleBits << 4) - log2_fixed16(frequency);
}

// Turns one histogram into a price per symbol. Absent symbols get the price of
// frequency 1 (the most expensive real symbol).
DIGAMMA_PRICE_FN void fill_prices(const std::uint64_t* histogram, std::uint32_t* prices,
                                  std::uint32_t count) {
    std::uint64_t total = 0;
    for (std::uint32_t symbol = 0; symbol < count; ++symbol) {
        total += histogram[symbol];
    }
    for (std::uint32_t symbol = 0; symbol < count; ++symbol) {
        std::uint64_t frequency = 0;
        if (histogram[symbol] != 0 && total != 0) {
            frequency = histogram[symbol] * kScale / total;
            if (frequency == 0) {
                frequency = 1;
            }
            if (frequency > kScale) {
                frequency = kScale;
            }
        }
        prices[symbol] = symbol_price(frequency == 0 ? 1 : static_cast<std::uint32_t>(frequency));
    }
}

// Mirrors the LL/ML value coding: one byte below 255, else 0xFF plus the
// canonical LEB128 of (value - 255).
DIGAMMA_PRICE_FN void append_value_histogram(std::uint64_t* histogram, std::uint32_t value) {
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
DIGAMMA_PRICE_FN std::uint8_t literal_context(const std::uint8_t* data,
                                              std::uint32_t position) {
    if (position == 0) {
        return 0;
    }
    return static_cast<std::uint8_t>(data[position - 1] >> 5);
}

DIGAMMA_PRICE_FN void zero_histograms(Histograms& histograms) {
    for (std::size_t context = 0; context < kContexts; ++context) {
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

// Price of a value written to the LL/ML stream.
DIGAMMA_PRICE_FN std::uint32_t value_price(const std::uint32_t* prices,
                                           std::uint32_t value) {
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
DIGAMMA_PRICE_FN std::uint32_t match_price(const Model& prices, std::uint32_t length,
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
DIGAMMA_PRICE_FN std::uint32_t literal_price(const Model& prices,
                                             const std::uint8_t* data,
                                             std::uint32_t position,
                                             std::uint32_t length) {
    if (length == 0) {
        return 0;
    }
    const std::uint8_t context = literal_context(data, position);
    const std::uint32_t first = prices.lit[context][data[position]];
    return first + (length - 1) * prices.literal_average;
}

DIGAMMA_PRICE_FN void price_candidate(Candidate& candidate, const Model& prices,
                                      const std::uint8_t* data, std::uint32_t position,
                                      bool rep) {
    candidate.price = match_price(prices, candidate.length, candidate.distance,
                                  candidate.rep_index, rep);
    candidate.gain =
        static_cast<std::int64_t>(literal_price(prices, data, position, candidate.length)) -
        static_cast<std::int64_t>(candidate.price);
}

// The CPU's length rule: longer wins; on equal length a REP match beats a
// chain match, a lower REP index beats a higher one (rep0..rep3, with a new
// distance after all of them), and rep0 is worth one byte against a chain
// match.
DIGAMMA_PRICE_FN bool better_by_length(const Candidate& candidate,
                                       const Candidate& current) {
    if (candidate.length != current.length) {
        if (candidate.rep_index == 0 && current.rep_index < 0 &&
            candidate.length + 1 == current.length) {
            return true;
        }
        return candidate.length > current.length;
    }
    const auto rank = [](int rep_index) {
        return rep_index >= 0 ? static_cast<std::uint32_t>(rep_index) : 4u;
    };
    return rank(candidate.rep_index) < rank(current.rep_index);
}

// Deterministic price order: more gain first, then the longer match, then the
// cheaper REP rank (rep0..rep3 before a new distance), then the smaller
// distance.
DIGAMMA_PRICE_FN bool better_by_price(const Candidate& candidate,
                                      const Candidate& current) {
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

// Histograms of a token sequence, then the prices of those histograms. Both
// token types (codec::dglz2::Token and LzParseToken) spell a literal run as
// kind 0, which is the only thing the loop needs to know about them.
template <typename Token>
DIGAMMA_PRICE_FN void build_prices(const Token* tokens, std::uint32_t count,
                                   const std::uint8_t* data, Model& prices,
                                   Histograms& histograms) {
    zero_histograms(histograms);

    std::uint8_t previous = 0;
    for (std::uint32_t index = 0; index < count; ++index) {
        const Token& token = tokens[index];
        if (static_cast<std::uint32_t>(token.kind) == 0) {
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
    for (std::size_t context = 0; context < kContexts; ++context) {
        fill_prices(histograms.lit[context], prices.lit[context], 256);
        for (std::size_t symbol = 0; symbol < 256; ++symbol) {
            literals += histograms.lit[context][symbol];
        }
    }
    // Weighted average literal price over the actual occurrences.
    std::uint64_t weighted = 0;
    for (std::size_t context = 0; context < kContexts; ++context) {
        for (std::size_t symbol = 0; symbol < 256; ++symbol) {
            weighted += histograms.lit[context][symbol] * prices.lit[context][symbol];
        }
    }
    const std::uint64_t average = literals == 0 ? 1 : weighted / literals;
    prices.literal_average = static_cast<std::uint32_t>(average < 1 ? 1 : average);
    fill_prices(histograms.ll, prices.ll, 256);
    fill_prices(histograms.ml, prices.ml, 256);
    fill_prices(histograms.rep, prices.rep, 5);
    for (std::size_t index = 0; index < 3; ++index) {
        fill_prices(histograms.distance[index], prices.distance[index], 256);
    }
}

// Modelled payload size of a whole token sequence under `prices`.
template <typename Token>
DIGAMMA_PRICE_FN std::uint64_t token_price(const Token* tokens, std::uint32_t count,
                                           const std::uint8_t* data, const Model& prices,
                                           bool rep) {
    std::uint64_t price = 0;
    std::uint8_t previous = 0;
    for (std::uint32_t index = 0; index < count; ++index) {
        const Token& token = tokens[index];
        if (static_cast<std::uint32_t>(token.kind) == 0) {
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

}  // namespace digamma::price
