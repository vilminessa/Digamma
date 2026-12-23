#include "digamma/codec/detail/dglz2/parser.hpp"

#include <algorithm>
#include <array>
#include <bit>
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

    // The slot holding `distance`, or -1. The state may hold one distance in
    // several slots (it starts as {1, 1, 1, 1}). The earliest slot is the
    // canonical index: any slot holding the distance yields a stream the
    // decoder reproduces (it applies use() to the code that was written), but
    // use() of different copies leaves different states - on {1, 5, 1, 1},
    // use(0) keeps the state and use(2) gives {1, 1, 5, 1} - so one fixed
    // choice keeps the parse deterministic.
    [[nodiscard]] int find(std::uint32_t distance) const noexcept {
        for (std::size_t index = 0; index < values_.size(); ++index) {
            if (values_[index] == distance) {
                return static_cast<int>(index);
            }
        }
        return -1;
    }

private:
    std::array<std::uint32_t, 4> values_{1, 1, 1, 1};
};

struct Candidate {
    std::uint32_t length = 0;
    std::uint32_t distance = 0;
    int rep_index = -1;
};

// --- token prices ----------------------------------------------------------
//
// Candidates are compared by estimated gain in bits, not by length: a match
// covers `length` bytes that would otherwise be literals, and pays for its
// entropy-coded streams (docs/DGLZ2.md §4.1, §5.1). The prices approximate the
// measured stream sizes of the ratio report (tests/unit/codec/dglz2/
// ratio_test.cpp): only their orderings and rough sizes matter, the arithmetic
// is integer, so the parse stays deterministic.

// A covered byte is one literal: LIT plus its share of the LL run length.
constexpr std::int32_t kLiteralBits = 8;

// ML stream: lz_value(length - 3). The stream is strongly peaked on the common
// lengths (measured H ~ 0.8-2.5 bits), so the base is low; one extra bit per
// doubling keeps long matches preferred without pricing them out.
//
// Precondition: length >= lz::kMinMatch. A match token is never shorter - the
// decoder's own minimum is 3 - and length 0 would make bit_width() underflow.
[[nodiscard]] constexpr std::int32_t ml_price(std::uint32_t length) noexcept {
    // Base price plus one bit per doubling of the length.
    return 2 + static_cast<std::int32_t>(std::bit_width(length) - 1);
}

// REP stream: rep0 dominates (measured 0.003-0.6 bits on prose and records),
// the later MTF slots are rare (measured ~10 bits for rep1), and a new distance
// (code 4) sits between them (0.4-8.8 bits depending on the corpus).
constexpr std::int32_t kRepBits[4] = {1, 10, 11, 12};
constexpr std::int32_t kNewDistanceRepBits = 3;

// D0/D1/D2, from the stream entropies of the ratio report (forced REP+LIT_CTX):
// D0 carries nearly all of the distance information and is close to uniform
// (measured H ~ 8 bits); D1/D2 are zero for distances below 256 / 65536 and
// the zero symbol is the cheapest of its stream (~1 bit), while a non-zero
// upper byte is rare. The 5 bits of a non-zero upper byte are an empirical
// middle ground (the measured per-symbol cost ranges ~2-6 bits depending on
// the corpus), not an entropy estimate.
constexpr std::int32_t kD0Bits = 8;
constexpr std::int32_t kDZeroBits = 1;
constexpr std::int32_t kDNonZeroBits = 5;

// The D0/D1/D2 bytes a new distance writes; D1/D2 are only present (and only
// priced) while the code needs them.
[[nodiscard]] constexpr std::int32_t distance_price(std::uint32_t distance) noexcept {
    const std::uint32_t dcode = distance - 1;
    std::int32_t bits = kD0Bits;
    bits += (dcode >> 8) == 0 ? kDZeroBits : kDNonZeroBits;
    bits += (dcode >> 16) == 0 ? kDZeroBits : kDNonZeroBits;
    return bits;
}

// Bits the match token costs in the streams: the ML code, then either the REP
// code or - for a new distance - the REP code "new" plus D0/D1/D2. Without REP
// every match writes its distance bytes and no REP symbol.
[[nodiscard]] std::int32_t match_price(const Candidate& candidate, bool rep) noexcept {
    const std::int32_t ml = ml_price(candidate.length);
    if (!rep) {
        return ml + distance_price(candidate.distance);
    }
    if (candidate.rep_index >= 0) {
        return ml + kRepBits[candidate.rep_index];
    }
    return ml + kNewDistanceRepBits + distance_price(candidate.distance);
}

// Estimated bits a candidate saves over coding its bytes as literals. 64-bit:
// the format allows a match of up to 2^32 - 1 bytes, and 8 * length does not
// fit 32 bits above 2^28 (the configured max_match is 1 MiB today, but the
// parser only sees ParseOptions).
[[nodiscard]] std::int64_t score(const Candidate& candidate, bool rep) noexcept {
    return static_cast<std::int64_t>(kLiteralBits) * static_cast<std::int64_t>(candidate.length) -
           static_cast<std::int64_t>(match_price(candidate, rep));
}

// True when `candidate` saves more bits than `current`. On an equal gain the
// REP code wins. The rule is harmless when the estimate is exactly equal: a
// REP code is never more expensive than writing the distance, and it leaves
// the MTF state in a different shape - for a duplicated distance use(i) and
// insert(X) give different states - so one fixed tie-break keeps the parse
// deterministic.
bool better(const Candidate& candidate, const Candidate& current, bool rep) {
    const std::int64_t candidate_score = score(candidate, rep);
    const std::int64_t current_score = score(current, rep);
    if (candidate_score != current_score) {
        return candidate_score > current_score;
    }
    return candidate.rep_index >= 0 && current.rep_index < 0;
}

// Longest match length that can no longer beat `best` in the REP search, so
// match_length() may stop there: a REP code can be up to that many bits
// cheaper than the best token, and every whole 8 bits of it is worth one byte
// of length. The ML price of the rep candidate is at least that of the
// shortest match, which makes the bound conservative.
[[nodiscard]] std::uint32_t rep_length_floor(const Candidate& best, int rep_index) noexcept {
    const std::int32_t discount = match_price(best, true) - (ml_price(lz::kMinMatch) + kRepBits[rep_index]);
    if (discount <= 0) {
        return best.length;
    }
    const auto bytes = static_cast<std::uint32_t>((discount + 7) / 8);
    return best.length > bytes ? best.length - bytes : 0;
}

std::optional<Candidate> best_at(const MatchFinder& finder, const RepState& reps,
                                const ParseOptions& options, std::uint32_t position,
                                std::uint32_t total, std::optional<std::uint32_t> hash) {
    std::optional<Candidate> best;
    if (hash) {
        if (const std::optional<Match> chain = finder.find_best(position, *hash, options.max_match)) {
            // The chain may land on a distance the MTF state already holds:
            // that is a REP, not a new distance. Classifying it here saves the
            // D0/D1/D2 bytes and keeps the move-to-front update in sync with
            // what the decoder will do.
            const int rep_index = options.rep ? reps.find(chain->distance) : -1;
            // A chain match of exactly kMinMatchEnc bytes at a NEW distance
            // does not pay for its token: ML + the REP "new" code (or no REP
            // stream) + D0/D1/D2 + the LL run split. Measured with the 4-byte
            // head probe on the ratio report: accepting it grows random_4m
            // from 4200013 B to 4230496 B (max, +30483 B) and from 4196504 B
            // to 4222258 B (auto, +25754 B); with the guard random_4m stays at
            // the baseline sizes while json/json_256k/json_1m still shrink.
            // A REP match (rep_index >= 0) costs about one bit, and a match
            // longer than kMinMatchEnc carries enough gain, so both stay.
            if (chain->length > lz::kMinMatchEnc || rep_index >= 0) {
                best = Candidate{chain->length, chain->distance, rep_index};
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
        // as {1, 1, 1, 1}): search each distinct distance once, at its
        // canonical slot.
        if (reps.find(distance) != static_cast<int>(index)) {
            continue;
        }
        // The best already is this distance (classified in the chain search):
        // the exact length and the price are known, nothing can improve.
        if (best && best->rep_index >= 0 && best->distance == distance) {
            continue;
        }
        // A rep match may be shorter than the current best and still save
        // more bits through its cheaper code: let the search descend by the
        // whole bytes the maximum price difference is worth.
        const std::uint32_t floor =
            best ? rep_length_floor(*best, static_cast<int>(index)) : std::uint32_t{0};
        const std::uint32_t length =
            finder.match_length(position - distance, position, max_length, floor);
        if (length < lz::kMinMatch) {
            continue;
        }
        const Candidate candidate{length, distance, static_cast<int>(index)};
        if (!best || better(candidate, *best, options.rep)) {
            best = candidate;
        }
    }
    return best;
}

}  // namespace

std::vector<Token> parse(std::span<const std::byte> data, const ParseOptions& options) {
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
        std::optional<Candidate> match = best_at(finder, reps, options, position, total, hash);

        std::uint32_t budget = options.match_finder.lazy;
        while (match && match->length < options.match_finder.nice_len && budget > 0 &&
               position + 1 < total) {
            --budget;
            const std::optional<std::uint32_t> next_hash = finder.insert_upto_and_hash(position + 1);
            const std::optional<Candidate> next =
                best_at(finder, reps, options, position + 1, total, next_hash);
            // The lazy step stays length-based: the same deferral that pays for
            // a cheaper REP code in the no-REP packing makes the token stream
            // irregular and costs more when REP and LIT contexts are packed
            // (measured +362 B on rep_records for -78 B without REP). Only the
            // candidate choice above uses the prices.
            if (next && next->length > match->length) {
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

}  // namespace digamma::codec::dglz2
