// Match finder: hash-table sizing by block size, the match_length contract
// (cheap reject, word-at-a-time comparison, early out) and the chain search.

#include <cstddef>
#include <cstdint>
#include <vector>

#include "dglz2_test_support.hpp"
#include "digamma/codec/detail/dglz2/encode_options.hpp"
#include "digamma/codec/detail/dglz2/match_finder.hpp"

namespace {

using digamma::codec::dglz2::hash_bits_for_size;
using digamma::codec::dglz2::Match;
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

TEST(parse_options_size_the_hash_table_by_block) {
    using digamma::codec::dglz2::Config;
    using digamma::codec::dglz2::parse_options_for;
    Config config;
    config.max = true;
    // The max preset alone carries 18 bits; for 1 MiB the block size wins
    // (19). A probe that copies the preset by hand used to miss exactly this.
    REQUIRE_EQ(parse_options_for(config, 1u << 20).match_finder.hash_bits, 19u);
    REQUIRE_EQ(parse_options_for(config, 1u << 20).match_finder.hash_bits,
               hash_bits_for_size(1u << 20));
    REQUIRE(parse_options_for(config, 1u << 20).search_all_reps);
    config.max = false;
    REQUIRE(!parse_options_for(config, 1u << 20).search_all_reps);
    REQUIRE_EQ(parse_options_for(config, 64 * 1024).match_finder.hash_bits, 16u);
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
