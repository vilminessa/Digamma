// Cost-based parse (encoder-only price model): the flag round-trips every
// corpus, stays off by default, and a repeated-distance match one byte shorter
// than a new-distance match wins on price even though it loses on length.

#include <cstddef>
#include <cstdint>
#include <vector>

#include "dglz2_test_support.hpp"
#include "digamma/codec/detail/dglz2/parser.hpp"

namespace {

using dglz2_test::bytes_from;
using dglz2_test::compress_ok;
using dglz2_test::Config;
using dglz2_test::Corpus;
using dglz2_test::decompress_ok;
using dglz2_test::params_of;
using digamma::codec::dglz2::parse;
using digamma::codec::dglz2::ParseOptions;
using digamma::codec::dglz2::Token;

const Token* match_at(const std::vector<Token>& tokens, std::uint32_t position) {
    for (const Token& token : tokens) {
        if (token.kind == Token::Kind::kMatch && token.position == position) {
            return &token;
        }
    }
    return nullptr;
}

}  // namespace

TEST(cost_parse_is_off_by_default) {
    const Config config;
    REQUIRE(!config.cost_parse);
}

TEST(cost_parse_roundtrips) {
    for (const Corpus& corpus : dglz2_test::corpora()) {
        for (const bool max : {false, true}) {
            for (const bool adaptive : {false, true}) {
                Config config;
                config.max = max;
                config.adaptive = adaptive;
                config.cost_parse = true;
                const std::vector<std::byte> payload = compress_ok(corpus.data, config);
                REQUIRE(decompress_ok(payload, static_cast<std::uint32_t>(corpus.data.size()),
                                      params_of(config)) == corpus.data);
            }
        }
    }
}

TEST(cost_parse_prefers_a_shorter_rep_match) {
    // "ABCDEFGH" then "ABCDEFGX" then "ABCDEFGH": after the match at 8 the
    // repeat distance rep0 is 8. At 16 the rep match is 7 bytes long, the best
    // new-distance match is 8. Length alone takes the new distance; the price
    // model takes the REP code (one symbol instead of three distance bytes).
    const std::vector<std::byte> data = bytes_from("ABCDEFGHABCDEFGXABCDEFGH");
    ParseOptions options;
    options.rep = true;
    options.search_all_reps = true;

    const std::vector<Token> baseline = parse(data, options);
    const Token* const baseline_match = match_at(baseline, 16);
    REQUIRE(baseline_match != nullptr);
    REQUIRE(baseline_match->rep_index < 0);
    REQUIRE_EQ(baseline_match->length, std::uint32_t{8});

    options.cost_parse = true;
    const std::vector<Token> priced = parse(data, options);
    const Token* const priced_match = match_at(priced, 16);
    REQUIRE(priced_match != nullptr);
    REQUIRE_EQ(priced_match->rep_index, 0);
    REQUIRE_EQ(priced_match->length, std::uint32_t{7});
}
