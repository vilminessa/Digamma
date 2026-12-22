// Parser-level DGLZ2 tests: a chain match must be classified against the
// current REP state (a REP code instead of D0/D1/D2, and the matching MTF
// update), the fast preset must really try rep1..rep3, and the MTF rule of the
// token stream must agree with the decoder's.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "dglz2_test_support.hpp"
#include "digamma/codec/detail/dglz2/encode_options.hpp"
#include "digamma/codec/detail/dglz2/parser.hpp"
#include "digamma/codec/lz/common.hpp"

namespace {

using dglz2_test::Config;
using dglz2_test::Corpus;
using digamma::codec::dglz2::parse;
using digamma::codec::dglz2::ParseOptions;
using digamma::codec::dglz2::parse_options_for;
using digamma::codec::dglz2::Token;
using digamma::codec::lz::kMinMatch;
using digamma::codec::lz::kMinMatchEnc;

// The decoder's move-to-front repeat state (docs/DGLZ2.md §5.1), replayed here
// to check what the parser recorded.
struct Mtf {
    std::array<std::uint32_t, 4> values{1, 1, 1, 1};

    [[nodiscard]] int find(std::uint32_t distance) const {
        for (std::size_t index = 0; index < values.size(); ++index) {
            if (values[index] == distance) {
                return static_cast<int>(index);
            }
        }
        return -1;
    }

    void use(std::size_t index) {
        const std::uint32_t chosen = values[index];
        for (std::size_t slot = index; slot > 0; --slot) {
            values[slot] = values[slot - 1];
        }
        values[0] = chosen;
    }

    void insert(std::uint32_t distance) {
        for (std::size_t slot = values.size() - 1; slot > 0; --slot) {
            values[slot] = values[slot - 1];
        }
        values[0] = distance;
    }
};

// Replays the token stream over `data`, mirroring the decoder's MTF rule, and
// checks every match against the state that is current at its position: a
// distance already in rep[] must carry its canonical slot, a new distance must
// not be in rep[] at all.
void check_mtf_invariant(const std::vector<std::byte>& data, const std::vector<Token>& tokens,
                         const ParseOptions& options) {
    Mtf mtf;
    std::uint32_t cursor = 0;
    for (const Token& token : tokens) {
        REQUIRE_EQ(token.position, cursor);
        REQUIRE(static_cast<std::uint64_t>(token.position) + token.length <= data.size());
        if (token.kind == Token::Kind::kLiteralRun) {
            REQUIRE_EQ(token.distance, 0u);
            REQUIRE_EQ(token.rep_index, -1);
        } else {
            REQUIRE_EQ(token.kind, Token::Kind::kMatch);
            REQUIRE(token.length >= kMinMatch);
            REQUIRE(token.distance >= 1);
            REQUIRE(token.distance <= token.position);
            REQUIRE(token.distance <= options.max_window);
            REQUIRE(token.rep_index >= -1);
            REQUIRE(token.rep_index < 4);
            if (!options.rep) {
                // No REP stream: the decoder has no MTF state to consult, and
                // a new distance must be long enough to pay for D0/D1/D2.
                REQUIRE_EQ(token.rep_index, -1);
                REQUIRE(token.length >= kMinMatchEnc);
            } else {
                if (token.rep_index < 0) {
                    // Only a REP match may be shorter than kMinMatchEnc: a new
                    // distance spends D0/D1/D2 and needs the longer minimum.
                    REQUIRE(token.length >= kMinMatchEnc);
                }
                const int slot = mtf.find(token.distance);
                if (token.rep_index >= 0) {
                    const auto index = static_cast<std::size_t>(token.rep_index);
                    REQUIRE_EQ(mtf.values[index], token.distance);
                    REQUIRE_EQ(slot, static_cast<int>(index));  // canonical (earliest) slot
                    mtf.use(index);
                } else {
                    REQUIRE_EQ(slot, -1);
                    mtf.insert(token.distance);
                }
            }
        }
        cursor += token.length;
    }
    REQUIRE_EQ(cursor, data.size());
}

void check_corpora(const ParseOptions& options) {
    for (const Corpus& corpus : dglz2_test::corpora()) {
        check_mtf_invariant(corpus.data, parse(corpus.data, options), options);
    }
}

const Token* match_at(const std::vector<Token>& tokens, std::uint32_t position) {
    for (const Token& token : tokens) {
        if (token.kind == Token::Kind::kMatch && token.position == position) {
            return &token;
        }
    }
    return nullptr;
}

}  // namespace

TEST(parser_mtf_invariant_fast) {
    check_corpora(parse_options_for(Config{}));
}

TEST(parser_mtf_invariant_max) {
    Config config;
    config.max = true;
    check_corpora(parse_options_for(config));
}

TEST(parser_mtf_invariant_rep0_only) {
    ParseOptions options = parse_options_for(Config{});
    options.search_all_reps = false;
    check_corpora(options);
}

TEST(parser_mtf_invariant_without_rep) {
    ParseOptions options = parse_options_for(Config{});
    options.rep = false;
    check_corpora(options);
}

TEST(parser_rep_roundtrip) {
    const std::vector<Corpus> corpora{
        {"text_5000", dglz2_test::text_bytes(5000)},
        {"json", dglz2_test::json_bytes()},
        {"rep_records", dglz2_test::rep_bytes(64 * 1024)},
        {"mixed_200k", dglz2_test::mixed_bytes()},
    };
    for (const bool use_max : {false, true}) {
        Config config;
        config.max = use_max;
        config.adaptive = false;  // force the REP parser under test
        config.rep = true;
        const auto params = dglz2_test::params_of(config);
        for (const Corpus& corpus : corpora) {
            const std::vector<std::byte> payload = dglz2_test::compress_ok(corpus.data, config);
            const std::vector<std::byte> decoded = dglz2_test::decompress_ok(
                payload, static_cast<std::uint32_t>(corpus.data.size()), params);
            REQUIRE(decoded == corpus.data);
        }
    }
}

TEST(fast_preset_searches_rep1) {
    // Both presets enable the full REP search: rep1..3 are real candidates.
    REQUIRE(parse_options_for(Config{}).search_all_reps);
    Config max_config;
    max_config.max = true;
    REQUIRE(parse_options_for(max_config).search_all_reps);

    // Layout: a match at distance 12 puts 12 at rep0 ({12, 1, 1, 1}); the run
    // of four X then a Y gives a 3-byte match at distance 1 - too short for the
    // chain (kMinMatchEnc), reachable only through rep1.
    const std::vector<std::byte> data = dglz2_test::bytes_from("ABCDEFGHIJKLABCDEMNOPQRSTUXXXXY");
    constexpr std::uint32_t kRun = 26;  // first X
    REQUIRE_EQ(data.size(), std::size_t{31});

    ParseOptions options = parse_options_for(Config{});
    const std::vector<Token> tokens = parse(data, options);
    check_mtf_invariant(data, tokens, options);
    const Token* match = match_at(tokens, kRun + 1);
    REQUIRE(match != nullptr);
    REQUIRE_EQ(match->length, 3u);
    REQUIRE_EQ(match->distance, 1u);
    REQUIRE_EQ(match->rep_index, std::int8_t{1});

    // Control: with rep0 only the chain cannot see the 3-byte match, so the
    // same position stays literal.
    ParseOptions rep0_only = options;
    rep0_only.search_all_reps = false;
    const std::vector<Token> literals = parse(data, rep0_only);
    check_mtf_invariant(data, literals, rep0_only);
    REQUIRE(match_at(literals, kRun + 1) == nullptr);
}

TEST(parser_is_deterministic) {
    // The prices are integer constants, so the parse is a pure function of
    // (data, options): two runs must agree token for token.
    for (const bool use_max : {false, true}) {
        Config config;
        config.max = use_max;
        const ParseOptions options = parse_options_for(config);
        for (const Corpus& corpus : dglz2_test::corpora()) {
            const std::vector<Token> first = parse(corpus.data, options);
            const std::vector<Token> second = parse(corpus.data, options);
            REQUIRE_EQ(first.size(), second.size());
            for (std::size_t index = 0; index < first.size(); ++index) {
                REQUIRE_EQ(first[index].position, second[index].position);
                REQUIRE_EQ(first[index].length, second[index].length);
                REQUIRE_EQ(first[index].distance, second[index].distance);
                REQUIRE_EQ(first[index].rep_index, second[index].rep_index);
                REQUIRE_EQ(first[index].kind, second[index].kind);
            }
        }
    }
}

TEST(compress_is_deterministic_with_rep) {
    // Same property one level up: the packed payload is byte-identical.
    Config config;
    config.max = true;
    config.adaptive = false;
    config.rep = true;
    const std::vector<std::byte> data = dglz2_test::rep_bytes(32 * 1024);
    REQUIRE(dglz2_test::compress_ok(data, config) == dglz2_test::compress_ok(data, config));
}

TEST(cost_aware_rep_beats_a_longer_chain_match) {
    // A 4-byte REP0 match against a 5-byte chain match at distance 70000. One
    // REP symbol costs ~1 bit, a new distance spends its REP code plus
    // D0/D1/D2 (~21 bits), so the shorter REP match saves 12 bits more; a pure
    // length ordering keeps the chain match, and a one-byte search floor never
    // even measures the 4-byte REP.
    //
    // Layout on filler that never contains 'A' (every byte >= 0x80):
    //   1000:  "AAAAX"   <- the chain target
    //   71000: "AAAAX"   <- and data[70999] = 'A': the run is 70999..71003,
    //                       so the chain match is 5 bytes at distance 70000
    //                       and the REP0 match is 4 bytes.
    std::vector<std::byte> data = dglz2_test::random_bytes(72000, 1);
    for (std::byte& value : data) {
        value = static_cast<std::byte>(std::to_integer<std::uint8_t>(value) | 0x80u);
    }
    constexpr std::uint32_t kFar = 1000;
    constexpr std::uint32_t kPosition = kFar + 70000;
    const std::vector<std::byte> pattern = dglz2_test::bytes_from("AAAAX");
    std::copy(pattern.begin(), pattern.end(), data.begin() + static_cast<std::ptrdiff_t>(kFar));
    std::copy(pattern.begin(), pattern.end(), data.begin() + static_cast<std::ptrdiff_t>(kPosition));
    data[kPosition - 1] = std::byte{'A'};

    for (const bool use_max : {false, true}) {
        Config config;
        config.max = use_max;
        const ParseOptions options = parse_options_for(config);
        const std::vector<Token> tokens = parse(data, options);
        check_mtf_invariant(data, tokens, options);
        const Token* match = match_at(tokens, kPosition);
        REQUIRE(match != nullptr);
        REQUIRE_EQ(match->length, 4u);
        REQUIRE_EQ(match->distance, 1u);
        REQUIRE_EQ(match->rep_index, std::int8_t{0});
    }
}

TEST(chain_match_is_classified_against_rep) {
    // "ABCDEF" repeats at distance 9 ({9, 1, 1, 1}), then a run of six X: at
    // the second X the chain finds a 5-byte match at distance 1, which sits in
    // rep1 - and in rep2/rep3 too (the state starts as {1, 1, 1, 1}), so the
    // canonical slot 1 is the one that must be reported.
    const std::vector<std::byte> data = dglz2_test::bytes_from("ABCDEFGHIABCDEFJXXXXXXK");
    constexpr std::uint32_t kSecondX = 17;

    for (const bool all_reps : {false, true}) {
        ParseOptions options = parse_options_for(Config{});
        options.search_all_reps = all_reps;
        const std::vector<Token> tokens = parse(data, options);
        check_mtf_invariant(data, tokens, options);
        const Token* match = match_at(tokens, kSecondX);
        REQUIRE(match != nullptr);
        REQUIRE_EQ(match->distance, 1u);
        REQUIRE_EQ(match->length, 5u);
        REQUIRE_EQ(match->rep_index, std::int8_t{1});
    }
}
