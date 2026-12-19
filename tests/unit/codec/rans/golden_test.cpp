// Bit-exact golden vectors from the rANS v1 specification.

#include <cstdint>
#include <vector>

#include "test_util.hpp"

using digamma::codec::rans::decode;
using digamma::codec::rans::encode;
using digamma::codec::rans::kDefaultParams;
using digamma::codec::rans::kLowerBound;
using digamma::codec::rans::kScale;
using digamma::codec::rans::EncoderOutput;
using digamma::codec::rans::Status;

TEST(rans_production_parameters) {
    REQUIRE_EQ(kScale, std::uint32_t{4096});
    REQUIRE_EQ(kLowerBound, std::uint32_t{0x00800000});
    REQUIRE(kDefaultParams.valid());
}

TEST(rans_golden_v0) {
    const auto params = rans_test::params_of(3, 256);  // M = 8, L = 256
    const auto table = rans_test::table_of({{'a', 5}, {'b', 3}});
    const auto input = rans_test::bytes_of("aab");

    EncoderOutput encoded;
    REQUIRE_EQ(encode(input, table, params, 1, encoded), Status::kOk);
    REQUIRE_EQ(encoded.state.size(), std::size_t{1});
    REQUIRE_EQ(encoded.state[0], std::uint32_t{0x000006DA});

    const auto lengths = rans_test::lane_lengths(encoded);
    REQUIRE_EQ(lengths.size(), std::size_t{1});
    REQUIRE_EQ(lengths[0], std::uint32_t{0});
    REQUIRE(rans_test::concat_regions(encoded).empty());

    const auto lut = rans_test::lut_of(table, params.scale);
    const auto decoded =
        rans_test::decode_all(encoded.state, lengths, {}, 3, lut, params);
    REQUIRE_EQ(decoded.size(), input.size());
    REQUIRE(decoded == input);
}

TEST(rans_golden_v1) {
    const auto params = rans_test::params_of(3, 256);  // M = 8, L = 256
    const auto table = rans_test::table_of({{'a', 2}, {'b', 2}, {'c', 2}, {'d', 2}});
    const auto input = rans_test::bytes_of("abcd");

    EncoderOutput encoded;
    REQUIRE_EQ(encode(input, table, params, 1, encoded), Status::kOk);
    REQUIRE_EQ(encoded.state.size(), std::size_t{1});
    REQUIRE_EQ(encoded.state[0], std::uint32_t{0x00000100});

    const auto lengths = rans_test::lane_lengths(encoded);
    REQUIRE_EQ(lengths[0], std::uint32_t{1});
    const auto payload = rans_test::concat_regions(encoded);
    REQUIRE_EQ(payload.size(), std::size_t{1});
    REQUIRE_EQ(std::to_integer<std::uint8_t>(payload[0]), std::uint8_t{0x72});

    const auto lut = rans_test::lut_of(table, params.scale);
    const auto decoded = rans_test::decode_all(encoded.state, lengths, payload, 4, lut, params);
    REQUIRE_EQ(decoded.size(), input.size());
    REQUIRE(decoded == input);
}

TEST(rans_golden_v2) {
    const auto table = rans_test::table_of({{'a', 2048}, {'b', 683}, {'n', 1365}});
    const auto input = rans_test::bytes_of("banana");

    EncoderOutput encoded;
    REQUIRE_EQ(encode(input, table, kDefaultParams, 1, encoded), Status::kOk);
    REQUIRE_EQ(encoded.state.size(), std::size_t{1});
    REQUIRE_EQ(encoded.state[0], std::uint32_t{0x00D80875});

    const auto lengths = rans_test::lane_lengths(encoded);
    REQUIRE_EQ(lengths[0], std::uint32_t{1});
    const auto payload = rans_test::concat_regions(encoded);
    REQUIRE_EQ(payload.size(), std::size_t{1});
    REQUIRE_EQ(std::to_integer<std::uint8_t>(payload[0]), std::uint8_t{0x64});

    const auto lut = rans_test::lut_of(table, kDefaultParams.scale);
    const auto decoded = rans_test::decode_all(encoded.state, lengths, payload, 6, lut, kDefaultParams);
    REQUIRE_EQ(decoded.size(), input.size());
    REQUIRE(decoded == input);
}

TEST(rans_golden_v3) {
    const auto table = rans_test::table_of({{'a', 2048}, {'b', 683}, {'n', 1365}});
    const auto input = rans_test::bytes_of("banana");

    EncoderOutput encoded;
    REQUIRE_EQ(encode(input, table, kDefaultParams, 2, encoded), Status::kOk);
    REQUIRE_EQ(encoded.state.size(), std::size_t{2});
    REQUIRE_EQ(encoded.state[0], std::uint32_t{0x1B00A801});
    REQUIRE_EQ(encoded.state[1], std::uint32_t{0x04000000});

    const auto lengths = rans_test::lane_lengths(encoded);
    REQUIRE_EQ(lengths.size(), std::size_t{2});
    REQUIRE_EQ(lengths[0], std::uint32_t{0});
    REQUIRE_EQ(lengths[1], std::uint32_t{0});
    REQUIRE(rans_test::concat_regions(encoded).empty());

    const auto lut = rans_test::lut_of(table, kDefaultParams.scale);
    const auto decoded = rans_test::decode_all(encoded.state, lengths, {}, 6, lut, kDefaultParams);
    REQUIRE_EQ(decoded.size(), input.size());
    REQUIRE(decoded == input);
}
