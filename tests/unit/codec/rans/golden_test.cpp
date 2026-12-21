// Bit-exact golden vectors from the rANS v1 specification.

#include <array>
#include <cstddef>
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
using digamma::codec::rans::write_frame;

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
    const auto decoded = rans_test::decode_all(encoded.state, lengths, {}, 3, 3, lut, params);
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
    const auto decoded = rans_test::decode_all(encoded.state, lengths, payload, 4, 4, lut, params);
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
    const auto decoded =
        rans_test::decode_all(encoded.state, lengths, payload, 6, 6, lut, kDefaultParams);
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
    const auto decoded =
        rans_test::decode_all(encoded.state, lengths, {}, 6, 6, lut, kDefaultParams);
    REQUIRE_EQ(decoded.size(), input.size());
    REQUIRE(decoded == input);
}

// Two lanes with a non-empty payload. Hand-computed for M = 8, L = 256 and
// the skewed model {a: 6, b: 2}: "abababab" puts four a's on lane 0 and four
// b's on lane 1. Lane 1 renormalises on its fourth b (16510 >= 16384),
// emitting 0x7E and ending in state 262; lane 0 never renormalises and ends
// in state 802.
TEST(rans_golden_multilane_renormalisation) {
    const auto params = rans_test::params_of(3, 256);  // M = 8, L = 256
    const auto table = rans_test::table_of({{'a', 6}, {'b', 2}});
    const auto input = rans_test::bytes_of("abababab");

    EncoderOutput encoded;
    REQUIRE_EQ(encode(input, table, params, 2, encoded), Status::kOk);
    REQUIRE_EQ(encoded.state.size(), std::size_t{2});
    REQUIRE_EQ(encoded.state[0], std::uint32_t{0x00000322});
    REQUIRE_EQ(encoded.state[1], std::uint32_t{0x00000106});

    const auto lengths = rans_test::lane_lengths(encoded);
    REQUIRE_EQ(lengths.size(), std::size_t{2});
    REQUIRE_EQ(lengths[0], std::uint32_t{0});
    REQUIRE_EQ(lengths[1], std::uint32_t{1});

    const auto payload = rans_test::concat_regions(encoded);
    REQUIRE_EQ(payload.size(), std::size_t{1});
    REQUIRE_EQ(std::to_integer<std::uint8_t>(payload[0]), std::uint8_t{0x7E});

    const auto lut = rans_test::lut_of(table, params.scale);
    const auto decoded = rans_test::decode_all(encoded.state, lengths, payload, 8, 8, lut, params);
    REQUIRE_EQ(decoded.size(), input.size());
    REQUIRE(decoded == input);
}

// A frequency-1 symbol forces a second renormalisation byte: the lane region
// starts at one byte per symbol and must grow on demand. Hand-computed for
// M = 4096, L = 2^23 and the table {'A': 4095, 'a': 1} (limit of 'a' = 2^19):
// from x = 2^23 the first 'a' emits 0x00 (x = 2^15) and ends in 2^27 + 4095;
// the second emits 0xFF (x = 2^19 + 15) and 0x0F (x = 2^11), ending in
// 2^23 + 4095. Three bytes for two symbols: the one-byte-per-symbol
// reservation is exhausted and the region doubles.
TEST(rans_golden_second_renormalisation_byte) {
    const auto table = rans_test::table_of({{'A', 4095}, {'a', 1}});
    const auto input = rans_test::bytes_of("aa");

    EncoderOutput encoded;
    REQUIRE_EQ(encode(input, table, kDefaultParams, 1, encoded), Status::kOk);
    REQUIRE_EQ(encoded.state.size(), std::size_t{1});
    REQUIRE_EQ(encoded.state[0], std::uint32_t{0x00800FFF});
    REQUIRE_EQ(encoded.regions[0].size(), std::size_t{3});
    REQUIRE_EQ(std::to_integer<std::uint8_t>(encoded.regions[0][0]), std::uint8_t{0x0F});
    REQUIRE_EQ(std::to_integer<std::uint8_t>(encoded.regions[0][1]), std::uint8_t{0xFF});
    REQUIRE_EQ(std::to_integer<std::uint8_t>(encoded.regions[0][2]), std::uint8_t{0x00});

    const auto lengths = rans_test::lane_lengths(encoded);
    const auto payload = rans_test::concat_regions(encoded);
    const auto lut = rans_test::lut_of(table, kDefaultParams.scale);
    const auto decoded =
        rans_test::decode_all(encoded.state, lengths, payload, 2, 2, lut, kDefaultParams);
    REQUIRE(decoded == input);
}

// Exact on-disk bytes of a single-lane frame for the V2 table ("banana").
TEST(rans_frame_golden_bytes_v2) {
    const auto table = rans_test::table_of({{'a', 2048}, {'b', 683}, {'n', 1365}});
    EncoderOutput encoded;
    REQUIRE_EQ(encode(rans_test::bytes_of("banana"), table, kDefaultParams, 1, encoded),
               Status::kOk);

    std::vector<std::byte> bytes;
    REQUIRE_EQ(write_frame(encoded, 6, bytes), Status::kOk);

    const std::array<std::uint8_t, 13> expected{
        0x06, 0x00, 0x00, 0x00,  // raw_size = 6
        0x75, 0x08, 0xD8, 0x00,  // state = 0x00D80875
        0x01, 0x00, 0x00, 0x00,  // lane_len = 1
        0x64,                   // payload
    };
    REQUIRE_EQ(bytes.size(), expected.size());
    for (std::size_t index = 0; index < expected.size(); ++index) {
        REQUIRE_EQ(std::to_integer<std::uint8_t>(bytes[index]), expected[index]);
    }
}
