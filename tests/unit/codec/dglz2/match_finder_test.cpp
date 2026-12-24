// Match finder: hash-table sizing by block size, the match_length contract
// (cheap reject, word-at-a-time comparison, early out) and the chain search.

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "dglz2_test_support.hpp"
#include "digamma/codec/detail/dglz2/encode_options.hpp"
#include "digamma/codec/detail/dglz2/match_finder.hpp"

namespace {

using digamma::codec::dglz2::hash_bits_for_size;
using digamma::codec::dglz2::Match;
using digamma::codec::dglz2::MatchCandidate;
using digamma::codec::dglz2::MatchFinder;
using digamma::codec::dglz2::MatchFinderParams;

}  // namespace

TEST(hash_bits_scale_with_block_size) {
    // clamp(floor(log2(n)) - 1, 16, 22)
    REQUIRE_EQ(hash_bits_for_size(0), 16u);
    REQUIRE_EQ(hash_bits_for_size(1u << 16), 16u);
    REQUIRE_EQ(hash_bits_for_size((1u << 17) - 1), 16u);
    REQUIRE_EQ(hash_bits_for_size(1u << 17), 16u);
    REQUIRE_EQ(hash_bits_for_size(1u << 18), 17u);
    REQUIRE_EQ(hash_bits_for_size(1u << 20), 19u);
    REQUIRE_EQ(hash_bits_for_size(1u << 21), 20u);
    REQUIRE_EQ(hash_bits_for_size(1u << 22), 21u);
    REQUIRE_EQ(hash_bits_for_size(1u << 23), 22u);
    REQUIRE_EQ(hash_bits_for_size(std::size_t{1} << 30), 22u);
}

TEST(parse_options_follow_the_presets) {
    using digamma::codec::dglz2::Config;
    using digamma::codec::dglz2::parse_options_for;
    Config config;
    config.max = true;
    REQUIRE(parse_options_for(config).search_all_reps);
    config.max = false;
    // Only the max preset searches every REP candidate.
    REQUIRE(!parse_options_for(config).search_all_reps);
}

TEST(match_length_returns_exact_length) {
    const std::vector<std::byte> data = dglz2_test::bytes_from("0123456701234567X");
    const MatchFinder finder(data, MatchFinderParams{});
    // Eight equal bytes, then a difference: the word comparison must report 8.
    REQUIRE_EQ(finder.match_length(0, 8, 9), 8u);
    // Fully equal ranges are capped by max_len.
    const std::vector<std::byte> zeros(64, std::byte{0});
    const MatchFinder zero_finder(zeros, MatchFinderParams{});
    REQUIRE_EQ(zero_finder.match_length(0, 1, 32), 32u);
}

TEST(match_length_rejects_cheaply) {
    const std::vector<std::byte> data = dglz2_test::bytes_from("abcdabcd");
    const MatchFinder finder(data, MatchFinderParams{});
    // best_len already reaches max_len: nothing to gain.
    REQUIRE_EQ(finder.match_length(0, 4, 4, 4), 0u);
    REQUIRE_EQ(finder.match_length(0, 4, 4, 7), 0u);
    // The byte at best_len differs: rejected without a full comparison.
    REQUIRE_EQ(finder.match_length(0, 5, 3, 2), 0u);
    // The byte at best_len matches, so the real comparison runs.
    REQUIRE_EQ(finder.match_length(0, 4, 4, 0), 4u);
}

TEST(match_length_counts_overlap) {
    const std::vector<std::byte> data = dglz2_test::repeat_to(dglz2_test::bytes_from("abc"), 64);
    const MatchFinder finder(data, MatchFinderParams{});
    // distance 3: the source period repeats, so the match is the whole tail.
    REQUIRE_EQ(finder.match_length(0, 3, 61), 61u);
}

TEST(find_best_walks_the_chain) {
    const std::vector<std::byte> data = dglz2_test::repeat_to(dglz2_test::bytes_from("abc"), 64);
    MatchFinder finder(data, MatchFinderParams{});
    finder.insert_upto(3);
    const std::optional<Match> match = finder.find_best(3);
    REQUIRE(match.has_value());
    REQUIRE_EQ(match->distance, 3u);
    REQUIRE_EQ(match->length, 61u);
}

TEST(find_best_breaks_at_the_length_cap) {
    // max_len below nice_len: the chain walk must stop on length >= max_length
    // (the walk test above always breaks on the nice_len shortcut first).
    const std::vector<std::byte> data = dglz2_test::repeat_to(dglz2_test::bytes_from("abc"), 64);
    MatchFinder finder(data, MatchFinderParams{});
    finder.insert_upto(3);
    const std::optional<Match> match = finder.find_best(3, 8);
    REQUIRE(match.has_value());
    REQUIRE_EQ(match->length, 8u);
    REQUIRE_EQ(match->distance, 3u);
}

TEST(find_best_respects_the_window) {
    const std::vector<std::byte> data = dglz2_test::repeat_to(dglz2_test::bytes_from("abc"), 64);
    MatchFinder finder(data, MatchFinderParams{}, 2);
    finder.insert_upto(3);
    REQUIRE(!finder.find_best(3).has_value());
}

TEST(find_best_needs_a_full_five_byte_hash) {
    const std::vector<std::byte> data = dglz2_test::bytes_from("abcd");
    MatchFinder finder(data, MatchFinderParams{});
    finder.insert_upto(4);
    REQUIRE(!finder.find_best(0).has_value());
}

TEST(find_best_probes_the_four_byte_head) {
    // "abcd" repeats with a different 5th byte: the 5-byte chain cannot see
    // the second occurrence, the chainless 4-byte head can.
    const std::vector<std::byte> data = dglz2_test::bytes_from("abcdQ----abcdR");
    MatchFinder finder(data, MatchFinderParams{});
    finder.insert_upto(9);
    const std::optional<Match> match = finder.find_best(9);
    REQUIRE(match.has_value());
    REQUIRE_EQ(match->length, 4u);
    REQUIRE_EQ(match->distance, 9u);
}

TEST(find_best_probes_the_four_byte_head_at_odd_positions) {
    // The earlier "abcd" sits at position 1 (odd): the 4-byte head must be
    // filled for every position, not only for even ones.
    const std::vector<std::byte> data = dglz2_test::bytes_from("XabcdQ---XabcdR");
    MatchFinder finder(data, MatchFinderParams{});
    finder.insert_upto(10);
    const std::optional<Match> match = finder.find_best(10);
    REQUIRE(match.has_value());
    REQUIRE_EQ(match->length, 4u);
    REQUIRE_EQ(match->distance, 9u);
}

TEST(find_best_keeps_a_five_byte_match_behind_the_four_byte_head) {
    // The newest 4-byte occurrence only matches four bytes ("abcdX"), an older
    // one matches all five ("abcde"): the 5-byte chain must still win.
    const std::vector<std::byte> data = dglz2_test::bytes_from("abcde---abcdX---abcde");
    MatchFinder finder(data, MatchFinderParams{});
    finder.insert_upto(16);
    const std::optional<Match> match = finder.find_best(16);
    REQUIRE(match.has_value());
    REQUIRE_EQ(match->length, 5u);
    REQUIRE_EQ(match->distance, 16u);
}

TEST(find_best_four_byte_probe_respects_the_window) {
    // Same input as above: the 4-byte match is at distance 9. A window of 9
    // includes it, a window of 8 excludes it.
    const std::vector<std::byte> data = dglz2_test::bytes_from("abcdQ----abcdR");
    MatchFinder in_window(data, MatchFinderParams{}, 9);
    in_window.insert_upto(9);
    const std::optional<Match> match = in_window.find_best(9);
    REQUIRE(match.has_value());
    REQUIRE_EQ(match->length, 4u);
    REQUIRE_EQ(match->distance, 9u);

    MatchFinder out_of_window(data, MatchFinderParams{}, 8);
    out_of_window.insert_upto(9);
    REQUIRE(!out_of_window.find_best(9).has_value());
}

TEST(find_pareto_probes_the_four_byte_head) {
    // The Pareto front starts with the same h4 candidate: a 4-byte match at a
    // new distance is the shortest (and newest) entry, and a longer chain match
    // is appended before the front is returned in decreasing length order.
    const std::vector<std::byte> data = dglz2_test::bytes_from("abcde---abcdX---abcde");
    MatchFinder finder(data, MatchFinderParams{});
    const std::optional<std::uint32_t> hash = finder.insert_upto_and_hash(16);
    REQUIRE(hash.has_value());
    std::array<MatchCandidate, 16> front{};
    const std::size_t count = finder.find_pareto(16, *hash, 1u << 20, front);
    REQUIRE_EQ(count, std::size_t{2});
    REQUIRE_EQ(front[0].length, 5u);
    REQUIRE_EQ(front[0].distance, 16u);
    REQUIRE_EQ(front[1].length, 4u);
    REQUIRE_EQ(front[1].distance, 8u);

    // Window: with a window narrower than the 4-byte match (distance 8) the
    // probe reports nothing.
    MatchFinder narrow(data, MatchFinderParams{}, 7);
    const std::optional<std::uint32_t> narrow_hash = narrow.insert_upto_and_hash(16);
    REQUIRE(narrow_hash.has_value());
    REQUIRE_EQ(narrow.find_pareto(16, *narrow_hash, 1u << 20, front), std::size_t{0});
}
