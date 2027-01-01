// Parser tests: the cost-aware mode is deterministic, keeps the token
// invariants of the block (coverage, bounds, REP/MTF consistency) and only
// changes the fast preset when it is explicitly asked to. The MTF replay of
// the decoder is checked on every corpus as well.
//
// Chain matches are classified against the current REP state: a chain match on
// a distance already in rep[] is coded as REP with the canonical (earliest)
// slot, and a 4-byte match on a new distance is rejected. The same rules apply
// to the length-based path, the priced greedy path and the optimal DP.

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <vector>

#include "dglz2_test_support.hpp"
#include "digamma/codec/detail/dglz2/encode_options.hpp"
#include "digamma/codec/detail/dglz2/parser.hpp"
#include "digamma/codec/lz/common.hpp"

namespace {

using dglz2_test::Config;
using dglz2_test::Corpus;
using digamma::codec::dglz2::CostMode;
using digamma::codec::dglz2::kFastParams;
using digamma::codec::dglz2::kMaxParams;
using digamma::codec::dglz2::kUltraParams;
using digamma::codec::dglz2::MatchCandidate;
using digamma::codec::dglz2::MatchFinder;
using digamma::codec::dglz2::parse;
using digamma::codec::dglz2::parse_options_for;
using digamma::codec::dglz2::ParseMode;
using digamma::codec::dglz2::ParseOptions;
using digamma::codec::dglz2::Token;
using digamma::codec::lz::kMinMatch;
using digamma::codec::lz::kMinMatchEnc;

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
        REQUIRE(token.length >= kMinMatch);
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
            REQUIRE(token.length >= kMinMatchEnc);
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

// The decoder's move-to-front repeat state (docs/DGLZ2.md §5.1), replayed here
// to check what the parser recorded.
struct Mtf {
    std::array<std::uint32_t, 4> values{1, 1, 1, 1};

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
// checks every match against the state that is current at its position: a REP
// code must name the canonical (earliest) slot of its distance and the copied
// bytes must equal the source.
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
            } else if (token.rep_index >= 0) {
                const auto index = static_cast<std::size_t>(token.rep_index);
                REQUIRE_EQ(mtf.values[index], token.distance);
                // Canonical slot: the earliest slot holding the distance.
                for (std::size_t earlier = 0; earlier < index; ++earlier) {
                    REQUIRE(mtf.values[earlier] != token.distance);
                }
                mtf.use(index);
            } else {
                // A new distance: it must not be in the MTF state, because a
                // chain match on a repeated distance is coded as REP with its
                // canonical slot. Only a REP match may be shorter than
                // kMinMatchEnc.
                for (std::size_t slot = 0; slot < mtf.values.size(); ++slot) {
                    REQUIRE(mtf.values[slot] != token.distance);
                }
                REQUIRE(token.length >= kMinMatchEnc);
                mtf.insert(token.distance);
            }
        }
        cursor += token.length;
    }
    REQUIRE_EQ(cursor, data.size());
}

// Every preset runs the full corpus set, including all 4 MiB entries: the
// max preset is slower, but dropping the small and random corpora would hide
// its cost-aware path on exactly those inputs.
void check_corpora(const ParseOptions& options) {
    for (const Corpus& corpus : dglz2_test::corpora()) {
        check_mtf_invariant(corpus.data, parse(corpus.data, options), options);
    }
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

const Token* match_at(const std::vector<Token>& tokens, std::uint32_t position) {
    for (const Token& token : tokens) {
        if (token.kind == Token::Kind::kMatch && token.position == position) {
            return &token;
        }
    }
    return nullptr;
}

void expect_match(const std::vector<Token>& tokens, std::uint32_t position, std::uint32_t length,
                   std::uint32_t distance, int rep_index) {
    const Token* token = match_at(tokens, position);
    REQUIRE(token != nullptr);
    REQUIRE_EQ(token->length, length);
    REQUIRE_EQ(token->distance, distance);
    REQUIRE_EQ(token->rep_index, static_cast<std::int8_t>(rep_index));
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

TEST(optimal_parse_is_deterministic_and_valid) {
    for (const Corpus& corpus : parse_corpora()) {
        const auto size = static_cast<std::uint32_t>(corpus.data.size());
        ParseOptions options = max_options();
        options.parse_mode = ParseMode::kOptimal;
        const std::vector<Token> first = parse(corpus.data, options);
        REQUIRE(first == parse(corpus.data, options));
        require_valid_tokens(first, size);
    }
}

TEST(optimal_parse_is_opt_in) {
    const std::vector<std::byte> data = dglz2_test::text_bytes(50000);
    // Auto on the max preset keeps the cost-aware greedy walk: the DP is
    // strictly opt-in because it is tens to hundreds of times slower.
    ParseOptions automatic = max_options();
    automatic.cost_mode = CostMode::kAuto;
    ParseOptions greedy = automatic;
    greedy.parse_mode = ParseMode::kGreedy;
    REQUIRE(parse(data, automatic) == parse(data, greedy));

    // Even an explicitly priced request does not turn the DP on.
    ParseOptions priced = automatic;
    priced.cost_mode = CostMode::kOn;
    REQUIRE(parse(data, priced) == parse(data, greedy));

    // The fast preset never enters the optimal path.
    ParseOptions fast;
    fast.match_finder = kFastParams;
    fast.search_all_reps = false;
    ParseOptions fast_greedy = fast;
    fast_greedy.parse_mode = ParseMode::kGreedy;
    REQUIRE(parse(data, fast) == parse(data, fast_greedy));
}

TEST(optimal_parse_changes_the_priced_walk) {
    // Same options except the parser: kGreedy runs the priced walk, kOptimal
    // the DP. A different token sequence proves the DP actually ran and won.
    const std::vector<std::byte> data = dglz2_test::prose_bytes(30000);
    ParseOptions options;
    options.match_finder = kFastParams;
    options.search_all_reps = false;
    options.cost_mode = CostMode::kOn;  // both parses are priced
    options.parse_mode = ParseMode::kGreedy;
    const std::vector<Token> greedy = parse(data, options);
    options.parse_mode = ParseMode::kOptimal;
    REQUIRE(parse(data, options) != greedy);
}

TEST(parse_options_carry_the_config_parser_fields) {
    Config config;
    config.parse_mode = ParseMode::kOptimal;
    config.optimal_window = 1024;
    const ParseOptions options = parse_options_for(config);
    REQUIRE(options.parse_mode == ParseMode::kOptimal);
    REQUIRE_EQ(options.optimal_window, std::uint32_t{1024});
    // The DP is the priced pass: opting into it turns the cost mode on even
    // when the max preset (which alone sets search_all_reps) is off.
    REQUIRE(options.cost_mode == CostMode::kOn);

    // The fast default keeps the greedy/cost-aware walk; the max preset
    // defaults to the optimal DP (ratio-first, slower encode).
    const ParseOptions defaults = parse_options_for(Config{});
    REQUIRE(defaults.parse_mode == ParseMode::kAuto);
    REQUIRE(defaults.cost_mode == CostMode::kAuto);
    REQUIRE_EQ(defaults.optimal_window, std::uint32_t{65536});

    Config max_config;
    max_config.max = true;
    const ParseOptions max_defaults = parse_options_for(max_config);
    REQUIRE(max_defaults.parse_mode == ParseMode::kOptimal);
    REQUIRE(max_defaults.cost_mode == CostMode::kOn);
    REQUIRE_EQ(max_defaults.optimal_window, std::uint32_t{65536});
}

TEST(optimal_window_variants_are_valid) {
    for (const Corpus& corpus : parse_corpora()) {
        const auto size = static_cast<std::uint32_t>(corpus.data.size());
        for (const std::uint32_t window : {64u, 512u, 2048u, 4096u}) {
            ParseOptions options = max_options();
            options.parse_mode = ParseMode::kOptimal;
            options.optimal_window = window;
            require_valid_tokens(parse(corpus.data, options), size);
        }
    }
}

TEST(pareto_front_is_non_dominated) {
    const std::vector<std::byte> data = dglz2_test::text_bytes(256 * 1024);
    MatchFinder finder(data, kMaxParams);
    std::array<MatchCandidate, 16> front{};
    std::size_t checked = 0;
    for (std::uint32_t position = 0; position + 5 <= data.size(); position += 257) {
        const std::optional<std::uint32_t> hash = finder.insert_upto_and_hash(position);
        if (!hash) {
            continue;
        }
        const std::size_t count = finder.find_pareto(position, *hash, 1u << 20, front);
        for (std::size_t index = 0; index < count; ++index) {
            REQUIRE(front[index].length >= kMinMatchEnc);
            REQUIRE(front[index].distance > 0);
            REQUIRE(front[index].distance <= position);
            // The candidate is a real match of at least the reported length.
            REQUIRE(finder.match_length(position - front[index].distance, position, 1u << 20) >=
                    front[index].length);
            // Non-dominated: lengths strictly decrease across the returned
            // front and so do distances (a shorter match is always closer).
            if (index > 0) {
                REQUIRE(front[index].length < front[index - 1].length);
                REQUIRE(front[index].distance < front[index - 1].distance);
            }
        }
        ++checked;
    }
    REQUIRE(checked > 0);
}

TEST(parser_mtf_invariant_fast) {
    check_corpora(parse_options_for(Config{}));
}

TEST(parser_mtf_invariant_max) {
    Config config;
    config.max = true;
    ParseOptions options = parse_options_for(config);
    // The MTF invariant is structural; optimal DP on 4 MiB corpora is too slow
    // for a Debug unit test, so keep the max preset's cost-aware greedy walk.
    options.parse_mode = ParseMode::kGreedy;
    check_corpora(options);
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
    options.parse_mode = ParseMode::kGreedy;
    check_corpora(options);
}

TEST(parser_mtf_invariant_max_without_rep) {
    Config config;
    config.max = true;
    ParseOptions options = parse_options_for(config);
    options.rep = false;
    options.parse_mode = ParseMode::kGreedy;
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
    // Same property one level up: the packed payload is byte-identical.
    Config config;
    config.max = true;
    config.adaptive = false;
    config.rep = true;
    const std::vector<std::byte> data = dglz2_test::rep_bytes(32 * 1024);
    REQUIRE(dglz2_test::compress_ok(data, config) == dglz2_test::compress_ok(data, config));
}

TEST(chain_match_is_classified_as_rep_in_fast_and_max) {
    // "ABCDEF" repeats at distance 9, so rep becomes {9, 1, 1, 1}. At the
    // second X of the six-X run the chain finds a 5-byte match at distance 1,
    // which sits in rep1..rep3: the parser must code it as REP with the
    // canonical (earliest) slot 1. Holds for the length-based fast preset and
    // the cost-aware max preset.
    const std::vector<std::byte> data = dglz2_test::bytes_from("ABCDEFGHIABCDEFJXXXXXXK");
    constexpr std::uint32_t kSecondX = 17;
    for (const bool use_max : {false, true}) {
        Config config;
        config.max = use_max;
        const ParseOptions options = parse_options_for(config);
        const std::vector<Token> tokens = parse(data, options);
        check_mtf_invariant(data, tokens, options);
        expect_match(tokens, 9, 6, 9, -1);
        expect_match(tokens, kSecondX, 5, 1, 1);
    }
}

TEST(chain_match_reaches_later_mtf_slots) {
    // Distances 40, 20 and 30 are inserted in that order, so the MTF state is
    // {30, 20, 40, 1} when the block at distance 40 appears again: the chain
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

TEST(chain_match_rejects_a_four_byte_new_distance) {
    // A 4-byte match at a new distance does not pay for its token, so the
    // parser must reject it; a 5-byte match at the same distance stays. Checked
    // with REP on and off, in the length-based and the priced parsers.
    std::vector<std::byte> data = increasing_filler(100);
    plant(data, 0, {0xF1, 0xF2, 0xF3, 0xF4});
    plant(data, 20, {0xF1, 0xF2, 0xF3, 0xF4});
    plant(data, 40, {0xF6, 0xF7, 0xF8, 0xF9, 0xFA});
    plant(data, 60, {0xF6, 0xF7, 0xF8, 0xF9, 0xFA});

    for (const bool use_max : {false, true}) {
        for (const bool rep : {false, true}) {
            Config config;
            config.max = use_max;
            ParseOptions options = parse_options_for(config);
            options.rep = rep;
            const std::vector<Token> tokens = parse(data, options);
            check_mtf_invariant(data, tokens, options);
            REQUIRE(match_at(tokens, 20) == nullptr);
            expect_match(tokens, 60, 5, 20, -1);
        }
    }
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

TEST(chain_match_classified_as_rep2_yields_to_an_equal_length_rep0) {
    // Setup on unique filler:
    //   0/10, 20/35, 40/70: 5-byte patterns at distances 10, 15 and 30 leave
    //   the MTF state {30, 15, 10, 1}: distance 10 is rep2, distance 30 is
    //   rep0.
    //   120, 140, 150: a 4-byte pattern S. At 140 the copy at 120 is at
    //   distance 20 (not in rep) and is rejected by the 4-byte rule, so the
    //   state stays unchanged. At 150 the chain finds S at 140 (distance 10,
    //   rep2) and rep0 holds the equal-length S at 120 (distance 30). The
    //   parser must measure rep0 and prefer it by its lower REP rank.
    std::vector<std::byte> data = increasing_filler(200);
    plant(data, 0, {0xC1, 0xC2, 0xC3, 0xC4, 0xC5});
    plant(data, 10, {0xC1, 0xC2, 0xC3, 0xC4, 0xC5});  // insert 10
    plant(data, 20, {0xD1, 0xD2, 0xD3, 0xD4, 0xD5});
    plant(data, 35, {0xD1, 0xD2, 0xD3, 0xD4, 0xD5});  // insert 15
    plant(data, 40, {0xE1, 0xE2, 0xE3, 0xE4, 0xE5});
    plant(data, 70, {0xE1, 0xE2, 0xE3, 0xE4, 0xE5});  // insert 30
    plant(data, 120, {0xFA, 0xFB, 0xFC, 0xFD});
    plant(data, 140, {0xFA, 0xFB, 0xFC, 0xFD});
    plant(data, 150, {0xFA, 0xFB, 0xFC, 0xFD});

    ParseOptions options = parse_options_for(Config{});
    const std::vector<Token> tokens = parse(data, options);
    check_mtf_invariant(data, tokens, options);
    expect_match(tokens, 10, 5, 10, -1);
    expect_match(tokens, 35, 5, 15, -1);
    expect_match(tokens, 70, 5, 30, -1);
    expect_match(tokens, 150, 4, 30, 0);
}

TEST(optimal_parse_mtf_invariant_corpora) {
    // Invariant coverage on the corpus set with the DP enabled. This is not a
    // selective check of a DP rule: parse() returns the cheapest of the
    // length-based, priced greedy and optimal candidates, so the returned
    // sequence may come from another candidate. The crafted tests below
    // compare kOptimal with kGreedy to pin the DP path.
    for (const Corpus& corpus : parse_corpora()) {
        ParseOptions options = max_options();
        options.cost_mode = CostMode::kOn;
        options.parse_mode = ParseMode::kOptimal;
        const std::vector<Token> tokens = parse(corpus.data, options);
        check_mtf_invariant(corpus.data, tokens, options);
    }
}

TEST(optimal_parse_classifies_a_chain_match_as_rep) {
    // The crafted prefix plants a 5-byte match at distance 9, then a six-X run
    // whose second X has a 5-byte chain match at distance 1 (rep1 after the
    // first match). The prose tail makes the optimal DP strictly cheaper than
    // the greedy priced walk, so the returned tokens really come from the DP;
    // the planted tokens are checked on the optimal result.
    std::vector<std::byte> data = dglz2_test::bytes_from("ABCDEFGHIABCDEFJXXXXXXK");
    const std::vector<std::byte> prose = dglz2_test::prose_bytes(30000);
    data.insert(data.end(), prose.begin(), prose.end());

    ParseOptions base = parse_options_for(Config{});
    base.search_all_reps = false;
    base.cost_mode = CostMode::kOn;
    ParseOptions greedy_options = base;
    greedy_options.parse_mode = ParseMode::kGreedy;
    ParseOptions optimal_options = base;
    optimal_options.parse_mode = ParseMode::kOptimal;

    const std::vector<Token> greedy = parse(data, greedy_options);
    const std::vector<Token> optimal = parse(data, optimal_options);
    REQUIRE(optimal != greedy);
    check_mtf_invariant(data, optimal, optimal_options);
    expect_match(optimal, 9, 6, 9, -1);
    expect_match(optimal, 17, 5, 1, 1);
}

TEST(optimal_parse_reaches_later_mtf_slots) {
    // Same construction as chain_match_reaches_later_mtf_slots, through the
    // optimal DP with search_all_reps=false: the chain match still lands in
    // rep slot 2 and the later distance-1 match in slot 3. The prose tail
    // makes the optimal DP strictly cheaper than the greedy priced walk.
    std::vector<std::byte> data = increasing_filler(180);
    plant(data, 0, {200, 201, 202, 203, 204});
    plant(data, 40, {200, 201, 202, 203, 204});
    plant(data, 50, {205, 206, 207, 208, 209});
    plant(data, 70, {205, 206, 207, 208, 209});
    plant(data, 80, {210, 211, 212, 213, 214});
    plant(data, 110, {210, 211, 212, 213, 214});
    plant(data, 150, {210, 211, 212, 213, 214});
    for (std::uint32_t position = 160; position < 166; ++position) {
        data[position] = std::byte{220};
    }
    const std::vector<std::byte> prose = dglz2_test::prose_bytes(30000);
    data.insert(data.end(), prose.begin(), prose.end());

    ParseOptions base = parse_options_for(Config{});
    base.search_all_reps = false;
    base.cost_mode = CostMode::kOn;
    ParseOptions greedy_options = base;
    greedy_options.parse_mode = ParseMode::kGreedy;
    ParseOptions optimal_options = base;
    optimal_options.parse_mode = ParseMode::kOptimal;

    const std::vector<Token> greedy = parse(data, greedy_options);
    const std::vector<Token> optimal = parse(data, optimal_options);
    REQUIRE(optimal != greedy);
    check_mtf_invariant(data, optimal, optimal_options);
    expect_match(optimal, 40, 5, 40, -1);
    expect_match(optimal, 70, 5, 20, -1);
    expect_match(optimal, 110, 5, 30, -1);
    expect_match(optimal, 150, 5, 40, 2);
    expect_match(optimal, 161, 5, 1, 3);
}

TEST(optimal_parse_rejects_a_four_byte_new_distance) {
    // Small-alphabet pseudo-random data (16 symbols) has many short repeats
    // and cheap distance prices, so the DP differs from the greedy walk. With
    // the 4-byte new-distance rule applied, the optimal result never contains
    // a length-4 new-distance token (in particular no token at 18569), while
    // the 5-byte match at 18136 stays. Verified selectively: temporarily
    // disabling only the rule in parse_optimal makes the DP emit a 4-byte
    // new-distance token at 18569 (distance 1331) and changes the optimal
    // stream from 721 to 723 tokens.
    std::vector<std::byte> data(30000);
    std::uint32_t state = 0x12345678u;
    for (std::size_t i = 0; i < data.size(); ++i) {
        state = state * 1664525u + 1013904223u;
        data[i] = static_cast<std::byte>(
            static_cast<std::uint8_t>(0x41u + (state >> 24) % 16u));
    }

    ParseOptions base = parse_options_for(Config{});
    base.search_all_reps = false;
    base.cost_mode = CostMode::kOn;
    ParseOptions greedy_options = base;
    greedy_options.parse_mode = ParseMode::kGreedy;
    ParseOptions optimal_options = base;
    optimal_options.parse_mode = ParseMode::kOptimal;

    const std::vector<Token> greedy = parse(data, greedy_options);
    const std::vector<Token> optimal = parse(data, optimal_options);
    REQUIRE(optimal != greedy);
    check_mtf_invariant(data, optimal, optimal_options);
    REQUIRE(match_at(optimal, 18569) == nullptr);
    expect_match(optimal, 18136, 5, 12163, -1);
    for (const Token& token : optimal) {
        if (token.kind == Token::Kind::kMatch && token.rep_index < 0) {
            REQUIRE(token.length > kMinMatchEnc);
        }
    }
}

TEST(parse_options_for_selects_ultra_match_finder) {
    Config config;
    config.ultra_match = true;
    const ParseOptions options = parse_options_for(config);
    REQUIRE_EQ(options.match_finder.max_chain, kUltraParams.max_chain);
    REQUIRE_EQ(options.match_finder.nice_len, kUltraParams.nice_len);
    REQUIRE_EQ(options.match_finder.lazy, kUltraParams.lazy);
    REQUIRE(options.search_all_reps);
    REQUIRE(options.parse_mode == ParseMode::kOptimal);
    REQUIRE(options.cost_mode == CostMode::kOn);

    // Opt-in only: default config keeps fast selection.
    Config def;
    const ParseOptions def_opts = parse_options_for(def);
    REQUIRE_EQ(def_opts.match_finder.max_chain, kFastParams.max_chain);
    REQUIRE(!def_opts.search_all_reps);
}

TEST(ultra_match_config_roundtrip) {
    Config config;
    config.max = true;
    config.ultra_match = true;
    const std::vector<std::byte> data = dglz2_test::prose_bytes(20000);
    const std::vector<std::byte> payload = dglz2_test::compress_ok(data, config);
    const std::vector<std::byte> restored =
        dglz2_test::decompress_ok(payload, static_cast<std::uint32_t>(data.size()),
                                  dglz2_test::params_of(config));
    REQUIRE(restored == data);
}
