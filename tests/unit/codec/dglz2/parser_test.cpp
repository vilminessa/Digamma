// Parser-level DGLZ2 tests: a chain match must be classified against the
// current REP state (a REP code instead of D0/D1/D2, and the matching MTF
// update), the fast preset must really try rep1..rep3, and the MTF rule of the
// token stream must agree with the decoder's.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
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
            // The decoder copies from the already decoded output, so every
            // byte of the match must equal its source `distance` bytes back.
            // Overlaps are fine: the copy reproduces the data's periodicity.
            for (std::uint32_t offset = 0; offset < token.length; ++offset) {
                REQUIRE_EQ(std::to_integer<std::uint32_t>(
                               data[token.position - token.distance + offset]),
                           std::to_integer<std::uint32_t>(data[token.position + offset]));
            }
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

// Filler for crafted streams: byte i at position i. No two positions share a
// byte, so unplanted regions never match at any distance below 256 and every
// match in the buffer is one the test planted.
std::vector<std::byte> increasing_filler(std::size_t count) {
    std::vector<std::byte> out(count);
    for (std::size_t index = 0; index < count; ++index) {
        out[index] = static_cast<std::byte>(index & 0xFFu);
    }
    return out;
}

void plant(std::vector<std::byte>& data, std::uint32_t position,
           std::initializer_list<std::uint8_t> bytes) {
    std::size_t offset = 0;
    for (const std::uint8_t value : bytes) {
        data[position + offset] = static_cast<std::byte>(value);
        ++offset;
    }
}

void expect_match(const std::vector<Token>& tokens, std::uint32_t position, std::uint32_t length,
                  std::uint32_t distance, int rep_index) {
    const Token* token = match_at(tokens, position);
    REQUIRE(token != nullptr);
    REQUIRE_EQ(token->length, length);
    REQUIRE_EQ(token->distance, distance);
    REQUIRE_EQ(token->rep_index, static_cast<std::int8_t>(rep_index));
}

void require_same_tokens(const std::vector<Token>& left, const std::vector<Token>& right) {
    REQUIRE_EQ(left.size(), right.size());
    for (std::size_t index = 0; index < left.size(); ++index) {
        REQUIRE_EQ(left[index].position, right[index].position);
        REQUIRE_EQ(left[index].length, right[index].length);
        REQUIRE_EQ(left[index].distance, right[index].distance);
        REQUIRE_EQ(left[index].rep_index, right[index].rep_index);
        REQUIRE_EQ(left[index].kind, right[index].kind);
    }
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

TEST(parser_mtf_invariant_max_rep0_only) {
    Config config;
    config.max = true;
    ParseOptions options = parse_options_for(config);
    options.search_all_reps = false;
    check_corpora(options);
}

TEST(parser_mtf_invariant_max_without_rep) {
    Config config;
    config.max = true;
    ParseOptions options = parse_options_for(config);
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

TEST(parser_is_deterministic_across_runs) {
    // A parse is a pure function of (data, options): an unrelated parse in
    // between - another corpus, the other preset, REP switched off, so every
    // path the parser has (MTF state, rep search, literal runs) is exercised
    // differently - must not change the tokens. This guards against hidden
    // mutable state (static tables, cached REP state) instead of repeating
    // the same call twice.
    const std::vector<Corpus> corpora = dglz2_test::corpora();
    const ParseOptions fast = parse_options_for(Config{});
    Config max_config;
    max_config.max = true;
    ParseOptions other = parse_options_for(max_config);
    other.rep = false;
    const Corpus& interleaved = corpora.back();
    for (const Corpus& corpus : corpora) {
        const std::vector<Token> first = parse(corpus.data, fast);
        (void)parse(interleaved.data, other);
        const std::vector<Token> second = parse(corpus.data, fast);
        require_same_tokens(first, second);
    }
}

TEST(compress_is_deterministic_with_rep) {
    // Same property one level up, interleaved like the parse test: packing
    // another corpus with other features in between must not change a byte.
    Config config;
    config.max = true;
    config.adaptive = false;
    config.rep = true;
    const std::vector<std::byte> data = dglz2_test::rep_bytes(32 * 1024);
    const std::vector<std::byte> first = dglz2_test::compress_ok(data, config);

    Config other;
    other.adaptive = false;
    other.rep = false;
    other.lit_ctx_bits = 0;
    (void)dglz2_test::compress_ok(dglz2_test::mixed_bytes(), other);

    REQUIRE(first == dglz2_test::compress_ok(data, config));
}

TEST(cost_aware_rep_beats_a_longer_chain_match) {
    // A 4-byte REP0 match against a 5-byte chain match at a longer distance.
    // One REP symbol costs ~1 bit, a new distance spends its REP code plus
    // D0/D1/D2 (~20 bits), so the shorter REP match saves more bits than the
    // chain match's extra byte is worth; a pure length ordering keeps the
    // chain match.
    //
    // Layout on unique filler (byte i at position i, so no unplanted 4-gram
    // repeats inside the buffer):
    //   40, 90:  "pqrst"   <- the 5-byte match at distance 50 puts 50 at REP0
    //   100:     "uvwxz"
    //   150:     "uvwx"    <- newest "uvwx": a 4-byte REP0 match
    //   200:     "uvwxz"   <- chain: 5 bytes at distance 100;
    //                          REP0:  4 bytes at distance 50
    // The planted byte values only occur in the filler after position 240, so
    // they cannot disturb the parse before 200.
    std::vector<std::byte> data = increasing_filler(250);
    plant(data, 40, {0xF1, 0xF2, 0xF3, 0xF4, 0xF5});
    plant(data, 90, {0xF1, 0xF2, 0xF3, 0xF4, 0xF5});
    plant(data, 100, {0xF6, 0xF7, 0xF8, 0xF9, 0xFB});
    plant(data, 150, {0xF6, 0xF7, 0xF8, 0xF9});
    plant(data, 200, {0xF6, 0xF7, 0xF8, 0xF9, 0xFB});

    for (const bool use_max : {false, true}) {
        Config config;
        config.max = use_max;
        const ParseOptions options = parse_options_for(config);
        const std::vector<Token> tokens = parse(data, options);
        check_mtf_invariant(data, tokens, options);
        expect_match(tokens, 90, 5, 50, -1);  // REP0 becomes 50
        expect_match(tokens, 200, 4, 50, 0);  // the shorter REP wins on price
    }
}

TEST(chain_match_rejects_a_four_byte_new_distance) {
    // With the 4-byte head probe a 4-byte chain match at a new distance is
    // found, but it does not pay for its token (ML + new REP + D0/D1/D2):
    // the parser must reject it. A 5-byte match at the same distance stays.
    std::vector<std::byte> data = increasing_filler(100);
    plant(data, 0, {0xF1, 0xF2, 0xF3, 0xF4});
    plant(data, 20, {0xF1, 0xF2, 0xF3, 0xF4});
    plant(data, 40, {0xF6, 0xF7, 0xF8, 0xF9, 0xFA});
    plant(data, 60, {0xF6, 0xF7, 0xF8, 0xF9, 0xFA});

    for (const bool rep : {false, true}) {
        ParseOptions options = parse_options_for(Config{});
        options.rep = rep;
        const std::vector<Token> tokens = parse(data, options);
        check_mtf_invariant(data, tokens, options);
        REQUIRE(match_at(tokens, 20) == nullptr);
        expect_match(tokens, 60, 5, 20, -1);
    }
}

TEST(price_floor_tracks_the_price_discount) {
    // The shortest match the decoder accepts (3 bytes, REP only) against a
    // 5-byte chain match. Prices: chain = ML(5)=4 + REP-new 3 + D0/D1/D2;
    // REP0 = ML(3)=3 + 1 = 4.
    //   far  (distance 1000, D0/D1/D2 = 14): discount 17 -> floor 2. The
    //        3-byte REP is measured and wins (score 20 against 19).
    //   near (distance 200, D0/D1/D2 = 10): discount 13 -> floor 3. The
    //        3-byte REP is NOT measured, because match_length() only returns
    //        matches strictly longer than the floor. That costs nothing: at
    //        equal length the REP scores 20 against 23, and an exact-floor
    //        candidate could only win on the equal-score tie-break, which
    //        needs the discount to be a whole number of bytes (16 here, not
    //        13) - so no winner is lost at the strict boundary.
    //
    // Filler never contains 'A' (every byte >= 0x80), and the planted copy is
    // only three A long, so it never shadows the run at kPosition - 1.
    struct Scenario {
        std::uint32_t distance;
        std::uint32_t expected_length;
        std::int8_t expected_rep;
    };
    constexpr std::uint32_t kPosition = 1100;
    std::vector<std::byte> data = dglz2_test::random_bytes(1200, 5);
    for (std::byte& value : data) {
        value = static_cast<std::byte>(std::to_integer<std::uint8_t>(value) | 0x80u);
    }
    // Four A at 1099..1102: the REP0 match at 1100 is 3 bytes.
    plant(data, kPosition - 1, {0x41, 0x41, 0x41, 0x41});

    for (const Scenario scenario : {Scenario{1000, 3, 0}, Scenario{200, 5, -1}}) {
        std::vector<std::byte> buffer = data;
        plant(buffer, kPosition - scenario.distance,
              {0x41, 0x41, 0x41, std::to_integer<std::uint8_t>(data[kPosition + 3]),
               std::to_integer<std::uint8_t>(data[kPosition + 4])});
        for (const bool use_max : {false, true}) {
            Config config;
            config.max = use_max;
            ParseOptions options = parse_options_for(config);
            // Greedy: the 4-byte head also finds a new 4-byte match one byte
            // later (data[1101..1104] repeats data[101..104]), and the lazy
            // step would defer the token under test to it. This test pins the
            // candidate choice at kPosition, not the lazy rule.
            options.match_finder.lazy = 0;
            const std::vector<Token> tokens = parse(buffer, options);
            check_mtf_invariant(buffer, tokens, options);
            expect_match(tokens, kPosition, scenario.expected_length,
                         scenario.expected_rep >= 0 ? 1u : scenario.distance,
                         scenario.expected_rep);
        }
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

TEST(chain_match_reaches_later_mtf_slots) {
    // Distances 40, 20 and 30 are inserted in that order, so the MTF state is
    // {30, 20, 40, 1} when the block at distance 40 appears again: the
    // classification must report slot 2. A later distance-1 chain match must
    // report slot 3. search_all_reps is off, so the rep loop only looks at
    // rep0 and every rep_index here comes from the chain classification.
    std::vector<std::byte> data = increasing_filler(180);
    plant(data, 0, {200, 201, 202, 203, 204});
    plant(data, 40, {200, 201, 202, 203, 204});   // insert 40
    plant(data, 50, {205, 206, 207, 208, 209});
    plant(data, 70, {205, 206, 207, 208, 209});   // insert 20
    plant(data, 80, {210, 211, 212, 213, 214});
    plant(data, 110, {210, 211, 212, 213, 214});  // insert 30
    plant(data, 150, {210, 211, 212, 213, 214});  // again at 40 -> slot 2
    for (std::uint32_t position = 160; position < 166; ++position) {
        data[position] = std::byte{220};  // six Z: distance-1 chain match
    }

    ParseOptions options = parse_options_for(Config{});
    options.search_all_reps = false;
    const std::vector<Token> tokens = parse(data, options);
    check_mtf_invariant(data, tokens, options);
    expect_match(tokens, 40, 5, 40, -1);
    expect_match(tokens, 70, 5, 20, -1);
    expect_match(tokens, 110, 5, 30, -1);
    expect_match(tokens, 150, 5, 40, 2);
    expect_match(tokens, 161, 5, 1, 3);
}

TEST(chain_match_skips_later_mtf_duplicates) {
    // A period-3 pattern inserts 3, a six-X run puts 1 at rep1, and a repeated
    // block inserts 5: the state is {5, 1, 3, 1}, with 1 duplicated in the
    // non-adjacent slots 1 and 3. The distance-1 chain match at the second run
    // must report slot 1, the earliest copy, not slot 3.
    std::vector<std::byte> data = increasing_filler(110);
    plant(data, 10, {230, 231, 232, 230, 231, 232, 230, 231});  // insert 3
    for (std::uint32_t position = 40; position < 46; ++position) {
        data[position] = std::byte{220};  // six X: chain distance 1 -> use(1)
    }
    plant(data, 70, {240, 241, 242, 243, 244});
    plant(data, 75, {240, 241, 242, 243, 244});  // insert 5
    for (std::uint32_t position = 100; position < 106; ++position) {
        data[position] = std::byte{221};  // six Y: chain distance 1
    }

    ParseOptions options = parse_options_for(Config{});
    options.search_all_reps = false;
    const std::vector<Token> tokens = parse(data, options);
    check_mtf_invariant(data, tokens, options);
    expect_match(tokens, 13, 5, 3, -1);
    expect_match(tokens, 41, 5, 1, 1);
    expect_match(tokens, 75, 5, 5, -1);
    expect_match(tokens, 101, 5, 1, 1);
}
