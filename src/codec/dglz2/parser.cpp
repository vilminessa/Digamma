#include "digamma/codec/detail/dglz2/parser.hpp"

#include <algorithm>
#include <array>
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
    // several slots (it starts as {1, 1, 1, 1}); use() of any copy leaves the
    // same state, so the earliest slot is the canonical index.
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

// A repeated distance is cheaper than a new one: it spends one REP symbol
// instead of three D bytes plus the REP code. So a rep match of equal length
// beats a chain match, and rep0 - the cheapest code, with no move-to-front
// shuffle - is worth one byte of length against a chain match. No price
// table is involved, only these fixed orderings.
bool better(const Candidate& candidate, const Candidate& current) {
    if (candidate.length != current.length) {
        if (candidate.rep_index == 0 && current.rep_index < 0 && candidate.length + 1 == current.length) {
            return true;
        }
        return candidate.length > current.length;
    }
    return candidate.rep_index >= 0 && current.rep_index < 0;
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
            best = Candidate{chain->length, chain->distance, rep_index};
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
        // Allow the comparison to reach the current best: a rep of equal
        // length wins, and rep0 may give up one byte.
        std::uint32_t best_length = best ? best->length : 0;
        if (best && best->rep_index < 0 && best_length > 0) {
            best_length -= 1;
        }
        const std::uint32_t length =
            finder.match_length(position - distance, position, max_length, best_length);
        if (length < lz::kMinMatch) {
            continue;
        }
        const Candidate candidate{length, distance, static_cast<int>(index)};
        if (!best || better(candidate, *best)) {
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
