#include "digamma/codec/detail/dglz2/parser.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>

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
    // Cost-aware fields, 1/16 bit units: the price of the match itself and
    // the gain over coding the same span as literals.
    std::uint32_t price = 0;
    std::int64_t gain = 0;
};

// A repeated distance is cheaper than a new one: it spends one REP symbol
// instead of three D bytes plus the REP code. So a rep match of equal length
// beats a chain match, and rep0 - the cheapest code, with no move-to-front
// shuffle - is worth one byte of length against a chain match. No price
// table is involved, only these fixed orderings.
bool better_by_length(const Candidate& candidate, const Candidate& current) {
    if (candidate.length != current.length) {
        if (candidate.rep_index == 0 && current.rep_index < 0 && candidate.length + 1 == current.length) {
            return true;
        }
        return candidate.length > current.length;
    }
    return candidate.rep_index >= 0 && current.rep_index < 0;
}

// Deterministic price order: more gain first, then the longer match, then the
// cheaper REP rank (rep0..rep3 before a new distance), then the smaller
// distance.
bool better_by_price(const Candidate& candidate, const Candidate& current) noexcept {
    if (candidate.gain != current.gain) {
        return candidate.gain > current.gain;
    }
    if (candidate.length != current.length) {
        return candidate.length > current.length;
    }
    const auto rank = [](int rep_index) noexcept {
        return rep_index >= 0 ? static_cast<std::uint32_t>(rep_index) : 4u;
    };
    if (rank(candidate.rep_index) != rank(current.rep_index)) {
        return rank(candidate.rep_index) < rank(current.rep_index);
    }
    return candidate.distance < current.distance;
}

// --- price model ------------------------------------------------------------
//
// Prices are 16 * -log2(p) in 1/16 bit units, derived from the symbol
// histograms of the first parse pass: exactly the histograms the codec's rANS
// tables are normalised from (scale 4096 = 12 bits).

constexpr std::size_t kPriceContexts = 8;  // 2^3 LIT contexts
constexpr std::uint32_t kPriceScaleBits = 12;
constexpr std::uint32_t kPriceScale = 1u << kPriceScaleBits;

// 16 * log2(1 + i/16) for i = 0..16, rounded and monotone.
constexpr std::array<std::uint32_t, 17> kLog2Fraction{
    0, 1, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 15, 16};

// 16 * log2(value), value >= 1, truncated to 1/16 bit: the integer part from
// the bit width, the fraction from linear interpolation of kLog2Fraction.
[[nodiscard]] constexpr std::uint32_t log2_fixed16(std::uint32_t value) noexcept {
    const std::uint32_t msb = static_cast<std::uint32_t>(std::bit_width(value)) - 1;
    std::uint32_t fraction = 0;
    if (msb > 0) {
        const std::uint32_t remainder = value - (1u << msb);
        const std::uint32_t shifted = remainder << 4;
        const std::uint32_t index = shifted >> msb;
        const std::uint32_t rest = shifted & ((1u << msb) - 1);
        fraction = kLog2Fraction[index];
        fraction += ((kLog2Fraction[index + 1] - kLog2Fraction[index]) * rest) >> msb;
    }
    return (msb << 4) + fraction;
}

[[nodiscard]] constexpr std::uint32_t symbol_price(std::uint32_t frequency) noexcept {
    return (kPriceScaleBits << 4) - log2_fixed16(frequency);
}

// Turns one histogram into a price per symbol. Absent symbols get the price of
// frequency 1 (the most expensive real symbol): they may still appear in the
// second pass, whose tables are rebuilt from its own tokens anyway.
template <std::size_t N>
void fill_prices(const std::array<std::uint64_t, N>& histogram,
                 std::array<std::uint32_t, N>& prices) noexcept {
    std::uint64_t total = 0;
    for (const std::uint64_t count : histogram) {
        total += count;
    }
    for (std::size_t symbol = 0; symbol < N; ++symbol) {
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
        prices[symbol] = symbol_price(static_cast<std::uint32_t>(frequency == 0 ? 1 : frequency));
    }
}

// Mirrors the LL/ML value coding: one byte below 255, else 0xFF plus the
// canonical LEB128 of (value - 255).
void append_value_histogram(std::array<std::uint64_t, 256>& histogram,
                            std::uint32_t value) noexcept {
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

struct PriceModel {
    std::array<std::array<std::uint32_t, 256>, kPriceContexts> lit{};
    std::array<std::uint32_t, 256> ll{};
    std::array<std::uint32_t, 256> ml{};
    std::array<std::uint32_t, 5> rep{};
    std::array<std::array<std::uint32_t, 256>, 3> distance{};
    std::uint32_t literal_average = 1;
};

// Context of the literal at `position`: the high 3 bits of the previous
// literal, like the LIT encoder with the default lit_ctx_bits. Segment
// restarts are not modelled here (the parser does not know segment_shift);
// they only slightly shift the average.
[[nodiscard]] std::uint8_t literal_context(std::span<const std::byte> data,
                                          std::uint32_t position) noexcept {
    if (position == 0) {
        return 0;
    }
    return static_cast<std::uint8_t>(std::to_integer<std::uint8_t>(data[position - 1]) >> 5);
}

[[nodiscard]] PriceModel build_prices(const std::vector<Token>& tokens,
                                      std::span<const std::byte> data) {
    std::array<std::array<std::uint64_t, 256>, kPriceContexts> lit{};
    std::array<std::uint64_t, 256> ll{};
    std::array<std::uint64_t, 256> ml{};
    std::array<std::uint64_t, 5> rep{};
    std::array<std::array<std::uint64_t, 256>, 3> distance{};

    std::uint8_t previous = 0;
    for (const Token& token : tokens) {
        if (token.kind == Token::Kind::kLiteralRun) {
            for (std::uint32_t offset = 0; offset < token.length; ++offset) {
                const std::uint8_t value =
                    std::to_integer<std::uint8_t>(data[token.position + offset]);
                ++lit[static_cast<std::size_t>(previous >> 5)][value];
                previous = value;
            }
            append_value_histogram(ll, token.length);
        } else {
            append_value_histogram(ml, token.length - lz::kMinMatch);
            if (token.rep_index >= 0) {
                ++rep[static_cast<std::size_t>(token.rep_index)];
            } else {
                ++rep[4];  // the REP stream writes 4 for a new distance
                const std::uint32_t dcode = token.distance - 1;
                ++distance[0][dcode & 0xFFu];
                ++distance[1][(dcode >> 8) & 0xFFu];
                ++distance[2][(dcode >> 16) & 0xFFu];
            }
        }
    }

    PriceModel prices;
    std::uint64_t literals = 0;
    for (std::size_t context = 0; context < kPriceContexts; ++context) {
        fill_prices(lit[context], prices.lit[context]);
        for (const std::uint64_t count : lit[context]) {
            literals += count;
        }
    }
    // Weighted average literal price over the actual occurrences.
    std::uint64_t weighted = 0;
    for (std::size_t context = 0; context < kPriceContexts; ++context) {
        for (std::size_t symbol = 0; symbol < 256; ++symbol) {
            weighted += lit[context][symbol] * prices.lit[context][symbol];
        }
    }
    prices.literal_average =
        literals == 0 ? 1 : static_cast<std::uint32_t>(std::max<std::uint64_t>(1, weighted / literals));
    fill_prices(ll, prices.ll);
    fill_prices(ml, prices.ml);
    fill_prices(rep, prices.rep);
    for (std::size_t index = 0; index < 3; ++index) {
        fill_prices(distance[index], prices.distance[index]);
    }
    return prices;
}

// Price of a value written to the LL/ML stream.
[[nodiscard]] std::uint32_t value_price(const std::array<std::uint32_t, 256>& prices,
                                       std::uint32_t value) noexcept {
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
[[nodiscard]] std::uint32_t match_price(const PriceModel& prices, std::uint32_t length,
                                       std::uint32_t distance, int rep_index,
                                       bool rep) noexcept {
    std::uint32_t price = value_price(prices.ml, length - lz::kMinMatch);
    if (rep_index >= 0) {
        price += prices.rep[static_cast<std::size_t>(rep_index)];
    } else {
        if (rep) {
            price += prices.rep[4];
        }
        const std::uint32_t dcode = distance - 1;
        price += prices.distance[0][dcode & 0xFFu] + prices.distance[1][(dcode >> 8) & 0xFFu] +
                 prices.distance[2][(dcode >> 16) & 0xFFu];
    }
    return price;
}

// Price of coding [position, position + length) as literals. The first byte
// uses its real LIT context, the rest the block's average literal price.
[[nodiscard]] std::uint32_t literal_price(const PriceModel& prices,
                                         std::span<const std::byte> data, std::uint32_t position,
                                         std::uint32_t length) noexcept {
    if (length == 0) {
        return 0;
    }
    const std::uint8_t context = literal_context(data, position);
    const std::uint32_t first =
        prices.lit[context][std::to_integer<std::uint8_t>(data[position])];
    return first + (length - 1) * prices.literal_average;
}

void price_candidate(Candidate& candidate, const PriceModel& prices,
                     std::span<const std::byte> data, std::uint32_t position,
                     bool rep) noexcept {
    candidate.price = match_price(prices, candidate.length, candidate.distance,
                                  candidate.rep_index, rep);
    candidate.gain =
        static_cast<std::int64_t>(literal_price(prices, data, position, candidate.length)) -
        static_cast<std::int64_t>(candidate.price);
}

// Modelled payload size of a whole token sequence under `prices` (LL values,
// LIT symbols with their context chain, ML/REP/D values). Table overhead is
// not included: both parses have a similar stream set.
[[nodiscard]] std::uint64_t token_price(const std::vector<Token>& tokens,
                                       std::span<const std::byte> data,
                                       const PriceModel& prices, bool rep) noexcept {
    std::uint64_t price = 0;
    std::uint8_t previous = 0;
    for (const Token& token : tokens) {
        if (token.kind == Token::Kind::kLiteralRun) {
            price += value_price(prices.ll, token.length);
            for (std::uint32_t offset = 0; offset < token.length; ++offset) {
                const std::uint8_t value =
                    std::to_integer<std::uint8_t>(data[token.position + offset]);
                price += prices.lit[static_cast<std::size_t>(previous >> 5)][value];
                previous = value;
            }
        } else {
            price += match_price(prices, token.length, token.distance, token.rep_index, rep);
        }
    }
    return price;
}

// Best match at `position`. With `prices` the candidates are ranked by gain
// (literal price of the span minus match price); without them the original
// length-based ordering is kept bit for bit.
std::optional<Candidate> best_at(const MatchFinder& finder, const RepState& reps,
                                 const ParseOptions& options, std::uint32_t position,
                                 std::uint32_t total, std::optional<std::uint32_t> hash,
                                 const PriceModel* prices, std::span<const std::byte> data) {
    std::optional<Candidate> best;
    if (hash) {
        if (prices == nullptr) {
            if (const std::optional<Match> chain =
                    finder.find_best(position, *hash, options.max_match)) {
                best = Candidate{chain->length, chain->distance, -1};
            }
        } else {
            // The Pareto front lists every non-dominated (length, distance)
            // pair: a shorter match may sit at a much cheaper distance. The
            // walk is bounded by the chain budget and nice_len.
            std::array<MatchCandidate, 16> front{};
            const std::size_t count =
                finder.find_pareto(position, *hash, options.max_match, front);
            for (std::size_t index = 0; index < count; ++index) {
                const MatchCandidate& chain = front[index];
                if (chain.length < lz::kMinMatchEnc) {
                    continue;
                }
                Candidate candidate{chain.length, chain.distance, -1};
                price_candidate(candidate, *prices, data, position, options.rep);
                if (!best || better_by_price(candidate, *best)) {
                    best = candidate;
                }
            }
        }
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
        // The MTF state may hold the same distance in several slots (it starts
        // as {1, 1, 1, 1}): search each distinct distance once.
        bool duplicate = false;
        for (std::size_t earlier = 0; earlier < index; ++earlier) {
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
        std::uint32_t best_length = best ? best->length : 0;
        if (best_length > 0 && (prices != nullptr || best->rep_index < 0)) {
            best_length -= 1;
        }
        const std::uint32_t length =
            finder.match_length(position - distance, position, max_length, best_length);
        if (length < lz::kMinMatch) {
            continue;
        }
        Candidate candidate{length, distance, static_cast<int>(index)};
        if (prices != nullptr) {
            price_candidate(candidate, *prices, data, position, options.rep);
            if (!best || better_by_price(candidate, *best)) {
                best = candidate;
            }
        } else if (!best || better_by_length(candidate, *best)) {
            best = candidate;
        }
    }
    return best;
}

// One greedy + lazy parse pass. `prices` selects the cost-aware decisions.
std::vector<Token> parse_pass(std::span<const std::byte> data, const ParseOptions& options,
                              const PriceModel* prices) {
    const std::uint32_t total = static_cast<std::uint32_t>(data.size());
    MatchFinder finder(data, options.match_finder, options.max_window);
    RepState reps;

    std::vector<Token> tokens;
    // Typical parses emit one token per few input bytes; the cap only keeps a
    // huge block from reserving gigabytes up front. A rare reallocation is
    // cheaper than that.
    tokens.reserve(std::min<std::size_t>(static_cast<std::size_t>(total) / 8 + 2, std::size_t{1} << 22));
    std::uint32_t position = 0;
    std::uint32_t literal_start = 0;
    while (position < total) {
        const std::optional<std::uint32_t> hash = finder.insert_upto_and_hash(position);
        std::optional<Candidate> match = best_at(finder, reps, options, position, total, hash, prices,
                                                data);

        std::uint32_t budget = options.match_finder.lazy;
        while (match && match->length < options.match_finder.nice_len && budget > 0 &&
               position + 1 < total) {
            --budget;
            const std::optional<std::uint32_t> next_hash = finder.insert_upto_and_hash(position + 1);
            const std::optional<Candidate> next =
                best_at(finder, reps, options, position + 1, total, next_hash, prices, data);
            const bool advance =
                next && (prices != nullptr ? next->gain > match->gain : next->length > match->length);
            if (advance) {
                ++position;
                match = next;
            } else {
                break;
            }
        }

        if (match) {
            tokens.push_back(Token::literal(literal_start, position - literal_start));
            tokens.push_back(Token::match(position, match->length, match->distance,
                                         static_cast<std::int8_t>(match->rep_index)));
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
        tokens.push_back(Token::literal(literal_start, total - literal_start));
    }
    return tokens;
}

// --- optimal parse ----------------------------------------------------------
//
// Windowed dynamic program over the block. cost[p] is the minimum price to
// reach position p; transitions are a literal, a match (every length of the
// match finder's Pareto front) and REP0..REP3. Only the best path per position
// survives, so the node stores that path's REP/MTF state (like LZMA's
// optimum), not a full (price, rep, run) state graph. LL values are charged
// exactly when a literal run closes, which is why a node also keeps the open
// run length; comparing nodes by "closed price + price of the open run" keeps
// paths with different run lengths comparable.

constexpr std::uint64_t kInfinitePrice = ~std::uint64_t{0};

struct DpNode {
    std::uint64_t price = kInfinitePrice;  // closed cost, 1/16 bit units
    std::uint64_t key = kInfinitePrice;    // price + price of the open run
    std::uint32_t previous = 0;
    std::uint32_t length = 0;    // last step: 1 for a literal, the match length else
    std::uint32_t distance = 0;  // last match distance
    std::uint32_t run = 0;       // open literal run length
    std::int8_t rep_index = -1;  // last match reused rep[rep_index]
    bool match = false;         // last step was a match
    std::array<std::uint32_t, 4> reps{1, 1, 1, 1};
};

std::uint32_t literal_byte_price(const PriceModel& prices, std::span<const std::byte> data,
                                 std::uint32_t position) noexcept {
    const std::uint8_t context = literal_context(data, position);
    return prices.lit[context][std::to_integer<std::uint8_t>(data[position])];
}

// Price of the open literal run: one LL value when the run closes (at the next
// match or at the end of the block).
std::uint64_t open_run_price(const PriceModel& prices, std::uint32_t run) noexcept {
    return run == 0 ? 0 : value_price(prices.ll, run);
}

// Deterministic tie-break: REP code first (rep0..rep3, then a new distance or a
// literal), then the longer token, then the smaller distance, then a match.
bool better_step(std::int8_t rep_index, std::uint32_t length, std::uint32_t distance, bool match,
                 const DpNode& node) noexcept {
    const auto rank = [](std::int8_t index) noexcept {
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
}

void relax_node(std::vector<DpNode>& nodes, std::uint32_t target, std::uint64_t price,
                std::uint64_t run_price, std::uint32_t from, std::uint32_t length,
                std::uint32_t distance, std::int8_t rep_index, bool match, std::uint32_t run,
                const std::array<std::uint32_t, 4>& reps) {
    DpNode& node = nodes[target];
    const std::uint64_t key = price + run_price;
    if (key > node.key) {
        return;
    }
    if (key == node.key && node.price != kInfinitePrice &&
        !better_step(rep_index, length, distance, match, node)) {
        return;
    }
    node.price = price;
    node.key = key;
    node.previous = from;
    node.length = length;
    node.distance = distance;
    node.rep_index = rep_index;
    node.match = match;
    node.run = run;
    node.reps = reps;
}

std::vector<Token> parse_optimal(std::span<const std::byte> data, const ParseOptions& options,
                                const PriceModel& prices) {
    const std::uint32_t total = static_cast<std::uint32_t>(data.size());
    std::vector<Token> tokens;
    if (total == 0) {
        return tokens;
    }

    MatchFinder finder(data, options.match_finder, options.max_window);
    // Bounds the window: tiny windows make the per-window state overhead
    // dominate, huge ones make one commit lag behind by too much work.
    const std::uint32_t window_limit = std::clamp(options.optimal_window, 64u, 65536u);
    std::vector<DpNode> nodes(static_cast<std::size_t>(window_limit) + 1);
    std::array<MatchCandidate, 16> front{};

    // Carried from one window to the next: the REP/MTF state and the literal
    // run that is still waiting for its closing LL value.
    std::array<std::uint32_t, 4> reps{1, 1, 1, 1};
    std::uint32_t pending_run = 0;
    std::uint32_t pending_start = 0;

    struct Step {
        std::uint32_t previous;
        std::uint32_t length;
        std::uint32_t distance;
        std::int8_t rep_index;
        bool match;
    };
    std::vector<Step> steps;
    steps.reserve(window_limit);

    for (std::uint32_t base = 0; base < total; base += window_limit) {
        const std::uint32_t window = std::min(window_limit, total - base);
        for (DpNode& node : nodes) {
            node = DpNode{};
        }
        nodes[0].price = 0;
        nodes[0].key = open_run_price(prices, pending_run);
        nodes[0].run = pending_run;
        nodes[0].reps = reps;

        for (std::uint32_t p = 0; p < window; ++p) {
            const std::uint32_t position = base + p;
            const std::optional<std::uint32_t> hash = finder.insert_upto_and_hash(position);
            const DpNode& current = nodes[p];
            if (current.price == kInfinitePrice) {
                continue;
            }
            const std::uint32_t max_length =
                std::min({total - position, window - p, options.max_match});
            // Every match closes the open run with one LL value, empty or not;
            // the LL price of the run is therefore always charged at closure.
            const std::uint64_t ll_close = value_price(prices.ll, current.run);

            relax_node(nodes, p + 1,
                       current.price + literal_byte_price(prices, data, position),
                       value_price(prices.ll, current.run + 1), p, 1, 0, -1, false,
                       current.run + 1, current.reps);

            if (max_length < lz::kMinMatch) {
                continue;
            }

            if (hash) {
                const std::size_t count = finder.find_pareto(position, *hash, max_length, front);
                for (std::size_t index = 0; index < count; ++index) {
                    const MatchCandidate& candidate = front[index];
                    if (candidate.length < lz::kMinMatchEnc) {
                        continue;
                    }
                    std::array<std::uint32_t, 4> next_reps = current.reps;
                    for (std::size_t slot = next_reps.size() - 1; slot > 0; --slot) {
                        next_reps[slot] = next_reps[slot - 1];
                    }
                    next_reps[0] = candidate.distance;
                    const std::uint64_t price =
                        current.price + ll_close +
                        match_price(prices, candidate.length, candidate.distance, -1, options.rep);
                    relax_node(nodes, p + candidate.length, price, 0, p, candidate.length,
                               candidate.distance, -1, true, 0, next_reps);
                }
            }

            if (options.rep) {
                const std::size_t rep_limit =
                    options.search_all_reps ? std::size_t{4} : std::size_t{1};
                for (std::size_t index = 0; index < rep_limit; ++index) {
                    const std::uint32_t distance = current.reps[index];
                    if (distance == 0 || distance > position || distance > options.max_window) {
                        continue;
                    }
                    bool duplicate = false;
                    for (std::size_t earlier = 0; earlier < index; ++earlier) {
                        if (current.reps[earlier] == distance) {
                            duplicate = true;
                            break;
                        }
                    }
                    if (duplicate) {
                        continue;
                    }
                    const std::uint32_t length =
                        finder.match_length(position - distance, position, max_length);
                    if (length < lz::kMinMatch) {
                        continue;
                    }
                    std::array<std::uint32_t, 4> next_reps = current.reps;
                    const std::uint32_t chosen = next_reps[index];
                    for (std::size_t slot = index; slot > 0; --slot) {
                        next_reps[slot] = next_reps[slot - 1];
                    }
                    next_reps[0] = chosen;
                    const std::uint64_t prefix =
                        current.price + ll_close + prices.rep[index];
                    // ML price is per value, so short lengths are cheap: relax
                    // the short ones exactly and the full length, which bounds
                    // the per-position work.
                    for (std::uint32_t candidate_length = lz::kMinMatch;
                         candidate_length <= length; ++candidate_length) {
                        if (candidate_length > 8 && candidate_length != length) {
                            continue;
                        }
                        const std::uint64_t price =
                            prefix + value_price(prices.ml, candidate_length - lz::kMinMatch);
                        relax_node(nodes, p + candidate_length, price, 0, p, candidate_length,
                                   distance, static_cast<std::int8_t>(index), true, 0, next_reps);
                    }
                }
            }
        }

        // Commit the window: backtrack its best path to the end.
        const DpNode& last = nodes[window];
        steps.clear();
        std::uint32_t cursor = window;
        while (cursor != 0) {
            const DpNode& node = nodes[cursor];
            steps.push_back(
                Step{node.previous, node.length, node.distance, node.rep_index, node.match});
            cursor = node.previous;
        }
        std::reverse(steps.begin(), steps.end());

        std::uint32_t position = base;
        for (const Step& step : steps) {
            if (!step.match) {
                ++pending_run;
                ++position;
                continue;
            }
            // The decoder expects one LL value per match: flush the run,
            // possibly empty, right before the match.
            tokens.push_back(Token::literal(pending_start, pending_run));
            tokens.push_back(Token::match(position, step.length, step.distance, step.rep_index));
            position += step.length;
            pending_run = 0;
            pending_start = position;
        }
        reps = last.reps;
        if (pending_run == 0) {
            pending_start = position;
        }
    }

    if (pending_run > 0) {
        tokens.push_back(Token::literal(pending_start, pending_run));
    }
    return tokens;
}

}  // namespace

std::vector<Token> parse(std::span<const std::byte> data, const ParseOptions& options) {
    const bool cost_aware = options.cost_mode == CostMode::kOn ||
                            (options.cost_mode == CostMode::kAuto && options.search_all_reps);
    std::vector<Token> tokens = parse_pass(data, options, nullptr);
    if (!cost_aware || data.empty()) {
        return tokens;
    }

    // Optimal DP is strictly opt-in: the max preset keeps the cost-aware
    // greedy walk by default (the DP is tens to hundreds of times slower).
    const bool optimal = options.parse_mode == ParseMode::kOptimal;

    // Second pass: price the first parse under its own entropy model, re-parse
    // with those prices, then score every candidate under its own model too
    // (the payload's tables are rebuilt from its tokens) and keep the cheapest.
    // Ties keep the earlier candidate, so the result is deterministic: the
    // length-based parse first, then the greedy priced one, then the DP.
    const PriceModel first_model = build_prices(tokens, data);
    std::vector<Token> best = std::move(tokens);
    std::uint64_t best_price = token_price(best, data, first_model, options.rep);

    std::vector<Token> priced = parse_pass(data, options, &first_model);
    {
        const PriceModel model = build_prices(priced, data);
        const std::uint64_t price = token_price(priced, data, model, options.rep);
        if (price < best_price) {
            best_price = price;
            best = std::move(priced);
        }
    }

    if (optimal) {
        std::vector<Token> optimal_tokens = parse_optimal(data, options, first_model);
        const PriceModel model = build_prices(optimal_tokens, data);
        const std::uint64_t price = token_price(optimal_tokens, data, model, options.rep);
        if (price < best_price) {
            best = std::move(optimal_tokens);
        }
    }
    return best;
}

}  // namespace digamma::codec::dglz2
