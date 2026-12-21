#include "digamma/codec/detail/dglz2/parser.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <optional>
#include <vector>

namespace digamma::codec::dglz2 {
namespace {

// Move-to-front repeat distances, initialised to {1, 1, 1, 1}.
class RepState {
public:
    [[nodiscard]] std::uint32_t operator[](std::size_t index) const noexcept {
        return values_[index];
    }

    void use(std::size_t index) noexcept {
        const std::uint32_t chosen = values_[index];
        for (std::size_t slot = index; slot > 0; --slot) {
            values_[slot] = values_[slot - 1];
        }
        values_[0] = chosen;
    }

    void insert(std::uint32_t distance) noexcept {
        for (std::size_t slot = values_.size() - 1; slot > 0; --slot) {
            values_[slot] = values_[slot - 1];
        }
        values_[0] = distance;
    }

private:
    std::array<std::uint32_t, 4> values_{1, 1, 1, 1};
};

struct Candidate {
    std::uint32_t length = 0;
    std::uint32_t distance = 0;
    int rep_index = -1;
};

bool better(const Candidate& candidate, const Candidate& current) {
    if (candidate.length != current.length) {
        return candidate.length > current.length;
    }
    // Equal length: a repeated distance is cheaper (no D0/D1/D2 bytes).
    return candidate.rep_index >= 0 && current.rep_index < 0;
}

// --- price model -----------------------------------------------------------
//
// The cost-based parse replaces "the longest match wins" by "the best
// estimated gain wins". Prices are integers in 1/16 bit units: only their
// comparisons matter, not their absolute value. The literal price comes from
// a first pass over the block (order-0 histogram); the match price is a fixed
// approximation of the ML code plus the distance bytes or the REP code. The
// bitstream does not change: this only steers the encoder.

constexpr std::uint32_t kPriceScale = 16;

// Cap of a single literal price. The cost parser is limited to blocks of at
// most kCostModelLimit bytes, so the u32 prefix sums below cannot overflow:
// 16 MiB * 255 < 2^32.
constexpr std::uint32_t kMaxLiteralPrice = 255;

// Blocks above this size keep the length-based parser (see kMaxLiteralPrice
// for the overflow bound). 16 MiB is the codec's window limit.
inline constexpr std::uint32_t kCostModelLimit = lz::kMaxWindow;

[[nodiscard]] std::uint32_t price_of(double bits) noexcept {
    const double scaled = bits * static_cast<double>(kPriceScale);
    if (!(scaled > 0.0)) {
        return 0;
    }
    if (scaled >= static_cast<double>(kMaxLiteralPrice)) {
        return kMaxLiteralPrice;
    }
    return static_cast<std::uint32_t>(scaled + 0.5);
}

[[nodiscard]] std::uint32_t floor_log2(std::uint32_t value) noexcept {
    return value < 2 ? 0 : 31 - std::countl_zero(value);
}

// Number of bytes of the canonical uleb128 of `value`.
[[nodiscard]] std::uint32_t uleb_bytes(std::uint32_t value) noexcept {
    std::uint32_t bytes = 1;
    while (value >= 128) {
        value >>= 7;
        ++bytes;
    }
    return bytes;
}

// Literal prices from the first pass: an order-0 histogram over the whole
// block, turned into capped prices and prefix-summed so a literal span costs
// O(1). An order-1 model was measured too: it did not improve the ratio (the
// LIT coder itself only sees a few high bits of the previous literal), so the
// simpler model is kept.
class LiteralPrices {
public:
    explicit LiteralPrices(std::span<const std::byte> data) {
        constexpr std::size_t kSymbols = 256;
        std::array<std::uint64_t, kSymbols> counts{};
        for (const std::byte value : data) {
            ++counts[std::to_integer<std::size_t>(value)];
        }
        const double total = static_cast<double>(data.size()) + static_cast<double>(kSymbols);
        std::array<std::uint32_t, kSymbols> price{};
        for (std::size_t symbol = 0; symbol < kSymbols; ++symbol) {
            price[symbol] =
                price_of(std::log2(total) - std::log2(static_cast<double>(counts[symbol]) + 1.0));
        }
        prefix_.resize(data.size() + 1);
        std::uint32_t sum = 0;
        for (std::size_t index = 0; index < data.size(); ++index) {
            sum += price[std::to_integer<std::size_t>(data[index])];
            prefix_[index + 1] = sum;
        }
    }

    // Price of the literals in [position, position + count).
    [[nodiscard]] std::uint32_t span(std::uint32_t position, std::uint32_t count) const noexcept {
        return prefix_[position + count] - prefix_[position];
    }

private:
    std::vector<std::uint32_t> prefix_;
};

// ML symbol, plus the varint tail of long lengths and a mild penalty per
// doubling (long matches are rarer). The ML stream is strongly peaked on the
// common lengths, so the base price is low.
[[nodiscard]] std::uint32_t ml_price(std::uint32_t length) noexcept {
    const std::uint32_t code = length - lz::kMinMatch;
    double bits = 2.0;
    if (code >= 255) {
        bits += 8.0 * static_cast<double>(uleb_bytes(code - 255));
    }
    bits += static_cast<double>(floor_log2(length));
    return price_of(bits);
}

// D0/D1/D2: the low byte always carries information; the higher bytes are
// mostly zero unless the distance needs them.
[[nodiscard]] std::uint32_t distance_price(std::uint32_t distance) noexcept {
    const std::uint32_t dcode = distance - 1;
    double bits = 8.0;
    bits += dcode >= 0x100 ? 5.0 : 1.0;
    bits += dcode >= 0x10000 ? 5.0 : 1.0;
    return price_of(bits);
}

// One REP symbol: rep0 is the most frequent code.
[[nodiscard]] std::uint32_t rep_code_price(int index) noexcept {
    return price_of(2.0 + static_cast<double>(index));
}

[[nodiscard]] std::uint32_t match_price(const Candidate& candidate) noexcept {
    const std::uint32_t base = ml_price(candidate.length) + price_of(2.0);  // ML + LL
    return candidate.rep_index >= 0 ? base + rep_code_price(candidate.rep_index)
                                    : base + distance_price(candidate.distance);
}

// Estimated gain of a candidate: what its covered literals would have cost
// minus the match token. Negative when the match is not worth its price.
[[nodiscard]] std::int64_t gain_of(const Candidate& candidate, std::uint32_t position,
                                  const LiteralPrices& prices) noexcept {
    return static_cast<std::int64_t>(prices.span(position, candidate.length)) -
           static_cast<std::int64_t>(match_price(candidate));
}

std::optional<Candidate> best_at(const MatchFinder& finder, const RepState& reps,
                                const ParseOptions& options, std::uint32_t position,
                                std::uint32_t total, const LiteralPrices* prices) {
    std::optional<Candidate> best;
    const auto consider = [&](const Candidate& candidate) {
        if (best) {
            if (prices != nullptr) {
                const std::int64_t gain = gain_of(candidate, position, *prices);
                const std::int64_t best_gain = gain_of(*best, position, *prices);
                if (gain < best_gain || (gain == best_gain && !better(candidate, *best))) {
                    return;
                }
            } else if (!better(candidate, *best)) {
                return;
            }
        }
        best = candidate;
    };
    if (const std::optional<Match> chain = finder.find_best(position, options.max_match)) {
        consider(Candidate{chain->length, chain->distance, -1});
    }
    if (!options.rep) {
        return best;
    }
    const std::uint32_t max_length =
        static_cast<std::uint32_t>(std::min<std::size_t>(total - position, options.max_match));
    const std::size_t rep_limit = options.search_all_reps ? std::size_t{4} : std::size_t{1};
    for (std::size_t index = 0; index < rep_limit; ++index) {
        const std::uint32_t distance = reps[index];
        if (distance == 0 || distance > position || distance > options.max_window) {
            continue;
        }
        // A rep distance costs no D bytes, so an equal-length rep match still
        // beats a chain match: allow the comparison to reach the current best.
        // In price mode the model decides, so the rep match is measured in
        // full: a rep one byte shorter can still be the cheaper token.
        std::uint32_t best_length = prices == nullptr && best ? best->length : 0;
        if (best && prices == nullptr && best->rep_index < 0 && best_length > 0) {
            best_length -= 1;
        }
        const std::uint32_t length =
            finder.match_length(position - distance, position, max_length, best_length);
        if (length < lz::kMinMatch) {
            continue;
        }
        consider(Candidate{length, distance, static_cast<int>(index)});
    }
    return best;
}

}  // namespace

std::vector<Token> parse(std::span<const std::byte> data, const ParseOptions& options) {
    const std::uint32_t total = static_cast<std::uint32_t>(data.size());
    MatchFinder finder(data, options.match_finder, options.max_window);
    RepState reps;

    // The price model needs one extra pass over the block; blocks above
    // kCostModelLimit keep the length-based parser.
    std::optional<LiteralPrices> model;
    if (options.cost_parse && total > 0 && total <= kCostModelLimit) {
        model.emplace(data);
    }
    const LiteralPrices* const prices = model ? &*model : nullptr;

    std::vector<Token> tokens;
    std::uint32_t position = 0;
    std::uint32_t literal_start = 0;
    while (position < total) {
        finder.insert_upto(position);
        std::optional<Candidate> match = best_at(finder, reps, options, position, total, prices);

        std::uint32_t budget = options.match_finder.lazy;
        while (match && match->length < options.match_finder.nice_len && budget > 0 &&
               position + 1 < total) {
            --budget;
            finder.insert_upto(position + 1);
            const std::optional<Candidate> next =
                best_at(finder, reps, options, position + 1, total, prices);
            bool take_next = false;
            if (next) {
                if (prices != nullptr) {
                    // Take the literal at `position` only when the next match's
                    // gain pays for it and beats the current match's gain.
                    const std::int64_t next_gain = gain_of(*next, position + 1, *prices);
                    const std::int64_t current_gain = gain_of(*match, position, *prices);
                    const std::int64_t literal =
                        static_cast<std::int64_t>(prices->span(position, 1));
                    take_next = next_gain - literal > current_gain;
                } else {
                    take_next = next->length > match->length;
                }
            }
            if (take_next) {
                ++position;
                match = next;
            } else {
                break;
            }
        }

        if (match) {
            tokens.push_back(Token{Token::Kind::kLiteralRun, literal_start, position - literal_start, 0, -1});
            tokens.push_back(Token{Token::Kind::kMatch, position, match->length, match->distance,
                                   match->rep_index});
            if (match->rep_index >= 0) {
                reps.use(static_cast<std::size_t>(match->rep_index));
            } else {
                reps.insert(match->distance);
            }
            position += match->length;
            literal_start = position;
        } else {
            ++position;
        }
    }
    if (literal_start < total) {
        tokens.push_back(Token{Token::Kind::kLiteralRun, literal_start, total - literal_start, 0, -1});
    }
    return tokens;
}

}  // namespace digamma::codec::dglz2
