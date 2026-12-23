// Parser tests: the cost-aware mode is deterministic, keeps the token
// invariants of the block (coverage, bounds, REP/MTF consistency) and only
// changes the fast preset when it is explicitly asked to. The MTF replay of
// the decoder is checked on every corpus as well.
//
// Merge note: dev-b's parser ranked candidates by its own fixed-bit price
// estimate and reclassified a chain match as REP. That semantics is not what
// the CUDA kernels mirror, and the CUDA ParseBackend can only decline the
// cost-aware jobs, not the length-based ones, so the merge kept master's
// parser. The tests pinning dev-b's variant (fast preset searching rep1, the
// price floor, the chain-to-REP classification) are therefore not part of this
// file; the generic invariants (MTF replay, round-trip, determinism) are.

#include <array>
#include <cstddef>
#include <cstdint>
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
                // A new distance. The parser does not reclassify a chain match
                // whose distance already sits in rep[]: the decoder simply
                // inserts it again (possibly duplicating an entry), which is
                // exactly what this replay does. Only a REP match may be
                // shorter than kMinMatchEnc.
                REQUIRE(token.length >= kMinMatchEnc);
                mtf.insert(token.distance);
            }
        }
        cursor += token.length;
    }
    REQUIRE_EQ(cursor, data.size());
}

// The max preset is much slower, so it only runs on the 256 KiB set; the fast
// preset keeps the full corpus (including the 4 MiB entries).
void check_corpora(const ParseOptions& options, bool use_max) {
    const std::vector<Corpus> corpora = use_max ? parse_corpora() : dglz2_test::corpora();
    for (const Corpus& corpus : corpora) {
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

    // The defaults stay auto/4096: the DP is opt-in.
    const ParseOptions defaults = parse_options_for(Config{});
    REQUIRE(defaults.parse_mode == ParseMode::kAuto);
    REQUIRE(defaults.cost_mode == CostMode::kAuto);
    REQUIRE_EQ(defaults.optimal_window, std::uint32_t{4096});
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
    check_corpora(parse_options_for(Config{}), false);
}

TEST(parser_mtf_invariant_max) {
    Config config;
    config.max = true;
    check_corpora(parse_options_for(config), true);
}

TEST(parser_mtf_invariant_rep0_only) {
    ParseOptions options = parse_options_for(Config{});
    options.search_all_reps = false;
    check_corpora(options, false);
}

TEST(parser_mtf_invariant_without_rep) {
    ParseOptions options = parse_options_for(Config{});
    options.rep = false;
    check_corpora(options, false);
}

TEST(parser_mtf_invariant_max_rep0_only) {
    Config config;
    config.max = true;
    ParseOptions options = parse_options_for(config);
    options.search_all_reps = false;
    check_corpora(options, true);
}

TEST(parser_mtf_invariant_max_without_rep) {
    Config config;
    config.max = true;
    ParseOptions options = parse_options_for(config);
    options.rep = false;
    check_corpora(options, true);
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
