#include "digamma/codec/detail/dglz2/parser.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

#include "digamma/codec/detail/dglz2/price_model.hpp"

namespace digamma::codec::dglz2 {
namespace {

// The earliest slot holding `distance`, or -1. The state may hold one
// distance in several slots (it starts as {1, 1, 1, 1}); the earliest slot is
// the canonical index: any slot holding the distance yields a stream the
// decoder reproduces, but use() of different copies leaves different states,
// so one fixed choice keeps the parse deterministic.
[[nodiscard]] int find_rep_slot(const std::array<std::uint32_t, 4>& reps,
                                 std::uint32_t distance) noexcept {
    for (std::size_t index = 0; index < reps.size(); ++index) {
        if (reps[index] == distance) {
            return static_cast<int>(index);
        }
    }
    return -1;
}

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

    // Canonical (earliest) slot of `distance`, or -1.
    [[nodiscard]] int find(std::uint32_t distance) const noexcept {
        return find_rep_slot(values_, distance);
    }

private:
    std::array<std::uint32_t, 4> values_{1, 1, 1, 1};
};

// The price model (candidate ranking, price tables, token-stream loops) is
// shared with the CUDA kernels:
// include/digamma/codec/detail/dglz2/price_model.hpp.
using Candidate = price::Candidate;
using PriceModel = price::Model;
using price::better_by_length;
using price::better_by_price;

static_assert(price::kMinMatch == lz::kMinMatch, "the shared price model takes the LZ minimum");

// --- price model ------------------------------------------------------------
//
// Prices are 16 * -log2(p) in 1/16 bit units, derived from the symbol
// histograms of the first parse pass: exactly the histograms the codec's rANS
// tables are normalised from (scale 4096 = 12 bits). The arithmetic is shared
// with the CUDA kernels (price_model.hpp); only the token-vector wrappers stay
// here.

[[nodiscard]] const std::uint8_t* bytes_of(std::span<const std::byte> data) noexcept {
    return reinterpret_cast<const std::uint8_t*>(data.data());
}

struct PriceWorkspace {
    PriceModel model{};
    price::Histograms histograms{};
};

void build_prices(const std::vector<Token>& tokens, std::span<const std::byte> data,
                  std::uint8_t ctx_bits, PriceWorkspace& ws) {
    price::build_prices(tokens.data(), static_cast<std::uint32_t>(tokens.size()), bytes_of(data),
                        ws.model, ws.histograms, ctx_bits);
}

using price::match_price;
using price::price_candidate;
using price::value_price;

// Modelled payload size of a whole token sequence under `prices` (LL values,
// LIT symbols with their context chain, ML/REP/D values). Table overhead is
// not included: both parses have a similar stream set.
[[nodiscard]] std::uint64_t token_price(const std::vector<Token>& tokens,
                                       std::span<const std::byte> data,
                                       const PriceModel& prices, bool rep) noexcept {
    return price::token_price(tokens.data(), static_cast<std::uint32_t>(tokens.size()),
                              bytes_of(data), prices, rep);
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
                // A chain match on a distance already in the MTF state is a
                // REP match: code it as REP to save D0/D1/D2 and keep the
                // move-to-front update in sync with the decoder.
                const int rep_index = options.rep ? reps.find(chain->distance) : -1;
                // A 4-byte match on a new distance does not pay for its token
                // (ML + new REP code + D0/D1/D2 + the LL run split): measured
                // with the 4-byte head probe on the ratio report, accepting it
                // grows random_4m from 4200013 B to 4230496 B (max). Keep a
                // REP match (about one bit) and every match longer than
                // kMinMatchEnc.
                if (chain->length > lz::kMinMatchEnc || rep_index >= 0) {
                    best = Candidate{chain->length, chain->distance, rep_index};
                }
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
                const int rep_index = options.rep ? reps.find(chain.distance) : -1;
                if (chain.length == lz::kMinMatchEnc && rep_index < 0) {
                    continue;
                }
                Candidate candidate{chain.length, chain.distance, rep_index};
                price_candidate(candidate, *prices, bytes_of(data), position, options.rep);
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
        // Allow every rep candidate to reach the current best: an equal-length
        // rep with a lower REP index wins, and rep0 may give up one byte. The
        // chain search may already have classified `best` as a REP match in
        // the non-priced path, so the comparison floor is lowered whenever a
        // best exists, not only for a chain candidate.
        std::uint32_t best_length = best ? best->length : 0;
        if (best_length > 0) {
            best_length -= 1;
        }
        const std::uint32_t length =
            finder.match_length(position - distance, position, max_length, best_length);
        if (length < lz::kMinMatch) {
            continue;
        }
        Candidate candidate{length, distance, static_cast<int>(index)};
        if (prices != nullptr) {
            price_candidate(candidate, *prices, bytes_of(data), position, options.rep);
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
    const std::uint8_t* const bytes = bytes_of(data);
    const std::uint8_t context = price::literal_context(bytes, position, prices.ctx_bits);
    return prices.lit[context][bytes[position]];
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
                    const int rep_index =
                        options.rep ? find_rep_slot(current.reps, candidate.distance) : -1;
                    if (candidate.length == lz::kMinMatchEnc && rep_index < 0) {
                        continue;
                    }
                    std::array<std::uint32_t, 4> next_reps = current.reps;
                    if (rep_index >= 0) {
                        const auto slot_index = static_cast<std::size_t>(rep_index);
                        const std::uint32_t chosen = next_reps[slot_index];
                        for (std::size_t slot = slot_index; slot > 0; --slot) {
                            next_reps[slot] = next_reps[slot - 1];
                        }
                        next_reps[0] = chosen;
                    } else {
                        for (std::size_t slot = next_reps.size() - 1; slot > 0; --slot) {
                            next_reps[slot] = next_reps[slot - 1];
                        }
                        next_reps[0] = candidate.distance;
                    }
                    const std::uint64_t price =
                        current.price + ll_close +
                        match_price(prices, candidate.length, candidate.distance, rep_index,
                                    options.rep);
                    relax_node(nodes, p + candidate.length, price, 0, p, candidate.length,
                               candidate.distance, static_cast<std::int8_t>(rep_index), true, 0,
                               next_reps);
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
    const std::uint8_t ctx_bits = options.lit_ctx_bits;

    // Second pass: price the first parse under its own entropy model, re-parse
    // with those prices, then score every candidate under its own model too
    // (the payload's tables are rebuilt from its tokens) and keep the cheapest.
    // Ties keep the earlier candidate, so the result is deterministic: the
    // length-based parse first, then the greedy priced one, then the DP.
    auto ws1 = std::make_unique<PriceWorkspace>();
    auto ws2 = std::make_unique<PriceWorkspace>();
    build_prices(tokens, data, ctx_bits, *ws1);
    const PriceModel& first_model = ws1->model;
    std::vector<Token> best = std::move(tokens);
    std::uint64_t best_price = price::token_price(best.data(), static_cast<std::uint32_t>(best.size()),
                                                  bytes_of(data), first_model, options.rep);

    std::vector<Token> priced = parse_pass(data, options, &first_model);
    {
        build_prices(priced, data, ctx_bits, *ws2);
        const PriceModel& model = ws2->model;
        const std::uint64_t price = price::token_price(
            priced.data(), static_cast<std::uint32_t>(priced.size()), bytes_of(data), model,
            options.rep);
        if (price < best_price) {
            best_price = price;
            best = std::move(priced);
        }
    }

    if (optimal) {
        std::vector<Token> optimal_tokens = parse_optimal(data, options, first_model);
        build_prices(optimal_tokens, data, ctx_bits, *ws2);
        const PriceModel& model = ws2->model;
        const std::uint64_t price = price::token_price(
            optimal_tokens.data(), static_cast<std::uint32_t>(optimal_tokens.size()),
            bytes_of(data), model, options.rep);
        if (price < best_price) {
            best = std::move(optimal_tokens);
        }
    }
    return best;
}

}  // namespace digamma::codec::dglz2
