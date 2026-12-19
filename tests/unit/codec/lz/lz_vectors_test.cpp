// Frozen test vectors A-G: the token streams must match the specification
// byte for byte.

#include <set>
#include <string>
#include <vector>

#include "lz_test_support.hpp"

namespace {

using digamma::codec::lz::Config;
using digamma::codec::lz::encode;
using digamma::codec::lz::fast_config;
using digamma::codec::lz::LzStreams;
using digamma::codec::lz::max_config;
using digamma::codec::lz::StreamIndex;
using lz_test::stream_hex;

std::string repeat(std::string_view unit, std::size_t count) {
    std::string out;
    out.reserve(unit.size() * count);
    for (std::size_t index = 0; index < count; ++index) {
        out.append(unit);
    }
    return out;
}

void check_streams(const std::vector<std::byte>& input, const Config& config, std::string_view lit,
                   std::string_view ll, std::string_view ml, std::string_view d0, std::string_view d1,
                   std::string_view d2) {
    const LzStreams streams = encode(input, config);
    REQUIRE_EQ(stream_hex(streams, StreamIndex::kLit), std::string(lit));
    REQUIRE_EQ(stream_hex(streams, StreamIndex::kLl), std::string(ll));
    REQUIRE_EQ(stream_hex(streams, StreamIndex::kMl), std::string(ml));
    REQUIRE_EQ(stream_hex(streams, StreamIndex::kD0), std::string(d0));
    REQUIRE_EQ(stream_hex(streams, StreamIndex::kD1), std::string(d1));
    REQUIRE_EQ(stream_hex(streams, StreamIndex::kD2), std::string(d2));
}

}  // namespace

TEST(vector_a_repeated_byte) {
    const std::vector<std::byte> input = lz_test::bytes_from(repeat("a", 16));
    check_streams(input, fast_config(), "61", "01", "0C", "00", "00", "00");
}

TEST(vector_b_period_three) {
    const std::vector<std::byte> input = lz_test::bytes_from("abcabcabcabc");
    check_streams(input, fast_config(), "616263", "03", "06", "02", "00", "00");
}

TEST(vector_c_abracadabra) {
    const std::vector<std::byte> input = lz_test::bytes_from("abracadabra");
    check_streams(input, fast_config(), "61627261636164", "07", "01", "06", "00", "00");
}

TEST(vector_d_adjacent_matches) {
    const std::vector<std::byte> input = lz_test::bytes_from("abcdefghabcdabcd");
    check_streams(input, fast_config(), "6162636465666768", "0800", "0101", "0703", "0000", "0000");
}

TEST(vector_e_long_match) {
    const std::vector<std::byte> input = lz_test::bytes_from(repeat("a", 1024));
    check_streams(input, fast_config(), "61", "01", "FFFD05", "00", "00", "00");
}

TEST(vector_f_all_literals) {
    std::vector<std::byte> input;
    uint32_t state = 0x12345678u;
    for (int index = 0; index < 300; ++index) {
        state = state * 1664525u + 1013904223u;
        input.push_back(static_cast<std::byte>(state >> 24));
    }
    // Precondition of the vector: no 4-gram repeats, so there is no match.
    std::set<uint32_t> seen;
    for (std::size_t index = 0; index + 4 <= input.size(); ++index) {
        REQUIRE(seen.insert(digamma::codec::lz::load_u32_le(input.data() + index)).second);
    }

    const LzStreams streams = encode(input, fast_config());
    REQUIRE_EQ(stream_hex(streams, StreamIndex::kLit), lz_test::to_hex(input));
    REQUIRE_EQ(stream_hex(streams, StreamIndex::kLl), std::string("FF2D"));
    REQUIRE(streams.view(StreamIndex::kMl).empty());
    REQUIRE(streams.view(StreamIndex::kD0).empty());
    REQUIRE(streams.view(StreamIndex::kD1).empty());
    REQUIRE(streams.view(StreamIndex::kD2).empty());
}

TEST(vector_g_empty_input) {
    const std::vector<std::byte> input;
    const LzStreams streams = encode(input, fast_config());
    for (std::size_t index = 0; index < digamma::codec::lz::kStreamCount; ++index) {
        const auto stream = static_cast<StreamIndex>(index);
        REQUIRE(streams.view(stream).empty());
        REQUIRE_EQ(streams.segments(stream).size(), std::size_t{1});
        REQUIRE_EQ(streams.segments(stream)[0], 0u);
    }
}

TEST(vectors_do_not_depend_on_the_preset) {
    // Both presets must produce the same tokens for these inputs.
    const std::vector<std::byte> repeated = lz_test::bytes_from(repeat("a", 16));
    check_streams(repeated, max_config(), "61", "01", "0C", "00", "00", "00");

    const std::vector<std::byte> long_match = lz_test::bytes_from(repeat("a", 1024));
    check_streams(long_match, max_config(), "61", "01", "FFFD05", "00", "00", "00");
}
