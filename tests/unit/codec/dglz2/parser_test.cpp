// Parser tests: the cost-aware mode is deterministic, keeps the token
// invariants of the block (coverage, bounds, REP/MTF consistency) and only
// changes the fast preset when it is explicitly asked to.

#include <cstddef>
#include <cstdint>
#include <vector>

#include "dglz2_test_support.hpp"
#include "digamma/codec/detail/dglz2/parser.hpp"

namespace {

using dglz2_test::Config;
using dglz2_test::Corpus;
using digamma::codec::dglz2::CostMode;
using digamma::codec::dglz2::kFastParams;
using digamma::codec::dglz2::kMaxParams;
using digamma::codec::dglz2::parse;
using digamma::codec::dglz2::ParseOptions;
using digamma::codec::dglz2::Token;

std::vector<Corpus> parse_corpora() {
    return {{"text_256k", dglz2_test::text_bytes(256 * 1024)},
            {"prose_256k", dglz2_test::prose_bytes(256 * 1024)},
            {"rep_records", dglz2_test::rep_bytes(64 * 1024)},
            {"mixed", dglz2_test::mixed_bytes()}};
}

ParseOptions max_options() {
    ParseOptions options;
    options.match_finder = kMaxParams;
    options.search_all_reps = true;
    return options;
}

// The token sequence of a block: gapless, in bounds, REP codes matching the
// move-to-front state, and the shortest-match rule per match kind.
void require_valid_tokens(const std::vector<Token>& tokens, std::uint32_t size) {
    std::uint32_t cursor = 0;
    std::uint32_t reps[4] = {1, 1, 1, 1};
    for (const Token& token : tokens) {
        REQUIRE_EQ(token.position, cursor);
        REQUIRE(token.length <= size - token.position);
        if (token.kind == Token::Kind::kLiteralRun) {
            REQUIRE_EQ(token.rep_index, std::int8_t{-1});
            cursor += token.length;
            continue;
        }
        REQUIRE(token.kind == Token::Kind::kMatch);
        REQUIRE(token.length >= digamma::codec::lz::kMinMatch);
        if (token.rep_index >= 0) {
            REQUIRE(token.rep_index < 4);
            REQUIRE_EQ(token.distance, reps[static_cast<std::size_t>(token.rep_index)]);
            const std::uint32_t chosen = reps[static_cast<std::size_t>(token.rep_index)];
            for (std::size_t slot = static_cast<std::size_t>(token.rep_index); slot > 0; --slot) {
                reps[slot] = reps[slot - 1];
            }
            reps[0] = chosen;
        } else {
            REQUIRE_EQ(token.rep_index, std::int8_t{-1});
            REQUIRE(token.distance > 0);
            REQUIRE(token.distance <= token.position);
            REQUIRE(token.length >= digamma::codec::lz::kMinMatchEnc);
            for (std::size_t slot = 3; slot > 0; --slot) {
                reps[slot] = reps[slot - 1];
            }
            reps[0] = token.distance;
        }
        cursor += token.length;
    }
    REQUIRE_EQ(cursor, size);
}

std::size_t count_rep_matches(const std::vector<Token>& tokens) {
    std::size_t count = 0;
    for (const Token& token : tokens) {
        if (token.kind == Token::Kind::kMatch && token.rep_index >= 0) {
            ++count;
        }
    }
    return count;
}

}  // namespace

TEST(cost_aware_parse_is_deterministic) {
    for (const Corpus& corpus : parse_corpora()) {
        ParseOptions options = max_options();
        options.cost_mode = CostMode::kOn;
        REQUIRE(parse(corpus.data, options) == parse(corpus.data, options));
    }
}

TEST(cost_aware_tokens_cover_the_block) {
    for (const Corpus& corpus : parse_corpora()) {
        const auto size = static_cast<std::uint32_t>(corpus.data.size());
        for (const CostMode mode : {CostMode::kOff, CostMode::kOn}) {
            ParseOptions options = max_options();
            options.cost_mode = mode;
            require_valid_tokens(parse(corpus.data, options), size);
        }
    }
}

TEST(cost_aware_prefers_rep_codes) {
    // Fixed-width records repeat their distances: the priced parse must not
    // use fewer REP codes than the length-based one.
    const std::vector<std::byte> data = dglz2_test::rep_bytes(64 * 1024);
    ParseOptions options = max_options();
    options.cost_mode = CostMode::kOff;
    const std::size_t plain = count_rep_matches(parse(data, options));
    options.cost_mode = CostMode::kOn;
    const std::size_t priced = count_rep_matches(parse(data, options));
    REQUIRE(priced >= plain);
}

TEST(cost_mode_auto_follows_the_preset) {
    const std::vector<std::byte> data = dglz2_test::text_bytes(50000);

    // Fast preset: auto keeps the length-based parse.
    ParseOptions fast;
    fast.match_finder = kFastParams;
    fast.search_all_reps = false;
    fast.cost_mode = CostMode::kAuto;
    ParseOptions fast_off = fast;
    fast_off.cost_mode = CostMode::kOff;
    REQUIRE(parse(data, fast) == parse(data, fast_off));

    // Max preset: auto runs the cost-aware parse.
    ParseOptions maximum = max_options();
    maximum.cost_mode = CostMode::kAuto;
    ParseOptions maximum_on = maximum;
    maximum_on.cost_mode = CostMode::kOn;
    REQUIRE(parse(data, maximum) == parse(data, maximum_on));
}
