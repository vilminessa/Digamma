// Validation of the header, the LEB128 codec and the reconstruction decoder.

#include <array>
#include <cstdint>
#include <limits>
#include <vector>

#include "lz_test_support.hpp"

namespace {

using digamma::codec::lz::Config;
using digamma::codec::lz::decode_from_streams;
using digamma::codec::lz::decode_from_streams_into;
using digamma::codec::lz::decode_header;
using digamma::codec::lz::decode_uleb128;
using digamma::codec::lz::DecodeOptions;
using digamma::codec::lz::encode;
using digamma::codec::lz::encode_header;
using digamma::codec::lz::encode_uleb128;
using digamma::codec::lz::fast_config;
using digamma::codec::lz::kFastParams;
using digamma::codec::lz::kMaxWindow;
using digamma::codec::lz::LzError;
using digamma::codec::lz::LzHeader;
using digamma::codec::lz::LzStreams;
using digamma::codec::lz::make_header;
using digamma::codec::lz::parse;
using digamma::codec::lz::StreamIndex;
using digamma::codec::lz::uleb128_size;
using digamma::codec::lz::VarintError;
using lz_test::stream_hex;

}  // namespace

TEST(header_roundtrip) {
    for (const uint32_t size : {0u, 1u, 65535u, 65536u, 65537u, 4u * 1024 * 1024}) {
        for (const uint8_t shift : {uint8_t{0}, uint8_t{16}}) {
            const LzHeader header = lz_test::make_header(size, shift);
            const auto decoded = decode_header(encode_header(header));
            REQUIRE(decoded.has_value());
            REQUIRE_EQ(decoded->version, header.version);
            REQUIRE_EQ(decoded->uncompressed_size, size);
            REQUIRE_EQ(decoded->segment_shift, shift);
            REQUIRE_EQ(decoded->num_segments, header.num_segments);
            REQUIRE_EQ(decoded->stream_mask, header.stream_mask);
            REQUIRE_EQ(decoded->window_block, header.window_block);
        }
    }
}

TEST(header_rejects_short_buffer) {
    const std::vector<std::byte> serialized = encode_header(lz_test::make_header(10));
    REQUIRE(!decode_header(std::span<const std::byte>(serialized.data(), serialized.size() - 1)).has_value());
}

TEST(header_rejects_bad_version) {
    std::vector<std::byte> serialized = encode_header(lz_test::make_header(10));
    serialized[0] = std::byte{2};
    REQUIRE(!decode_header(serialized).has_value());
}

TEST(header_rejects_unknown_flags) {
    std::vector<std::byte> serialized = encode_header(lz_test::make_header(10));
    serialized[1] = std::byte{0x04};
    REQUIRE(!decode_header(serialized).has_value());
}

TEST(header_rejects_reserved_fields) {
    std::vector<std::byte> first = encode_header(lz_test::make_header(10));
    first[2] = std::byte{1};
    REQUIRE(!decode_header(first).has_value());

    std::vector<std::byte> second = encode_header(lz_test::make_header(10));
    second[10] = std::byte{1};
    REQUIRE(!decode_header(second).has_value());
}

TEST(header_rejects_bad_segment_shift) {
    std::vector<std::byte> serialized = encode_header(lz_test::make_header(10));
    serialized[8] = std::byte{8};
    REQUIRE(!decode_header(serialized).has_value());
}

TEST(header_rejects_bad_stream_mask) {
    std::vector<std::byte> serialized = encode_header(lz_test::make_header(10));
    serialized[9] = std::byte{0x40};
    REQUIRE(!decode_header(serialized).has_value());
}

TEST(header_rejects_num_segments_mismatch) {
    std::vector<std::byte> serialized = encode_header(lz_test::make_header(10));
    serialized[12] = std::byte{2};
    REQUIRE(!decode_header(serialized).has_value());
}

TEST(uleb128_roundtrip) {
    std::array<std::byte, 8> buffer{};
    for (const uint32_t value : {0u, 1u, 127u, 128u, 254u, 255u, 300u, 16383u, 16384u, 0xFFFFFFFFu}) {
        const std::size_t written = encode_uleb128(value, buffer);
        REQUIRE_EQ(written, uleb128_size(value));
        std::size_t offset = 0;
        const auto decoded = decode_uleb128(std::span<const std::byte>(buffer.data(), written), offset);
        REQUIRE(decoded.ok());
        REQUIRE_EQ(decoded.value, value);
        REQUIRE_EQ(offset, written);
    }
}

TEST(uleb128_rejects_truncated) {
    const std::array<std::byte, 1> data{std::byte{0x80}};
    std::size_t offset = 0;
    REQUIRE_EQ(decode_uleb128(data, offset).error, VarintError::kTruncated);
    REQUIRE_EQ(offset, std::size_t{0});
}

TEST(uleb128_rejects_non_canonical) {
    const std::array<std::byte, 2> data{std::byte{0x80}, std::byte{0x00}};
    std::size_t offset = 0;
    REQUIRE_EQ(decode_uleb128(data, offset).error, VarintError::kNonCanonical);
}

TEST(uleb128_rejects_too_long) {
    const std::array<std::byte, 6> data{std::byte{0x80}, std::byte{0x80}, std::byte{0x80},
                                       std::byte{0x80}, std::byte{0x80}, std::byte{0x00}};
    std::size_t offset = 0;
    REQUIRE_EQ(decode_uleb128(data, offset).error, VarintError::kTooLong);
}

TEST(uleb128_rejects_overflow) {
    const std::array<std::byte, 5> data{std::byte{0xFF}, std::byte{0xFF}, std::byte{0xFF},
                                       std::byte{0xFF}, std::byte{0x7F}};
    std::size_t offset = 0;
    REQUIRE_EQ(decode_uleb128(data, offset).error, VarintError::kOverflow);
}

TEST(uleb128_rejects_offset_past_end) {
    const std::array<std::byte, 2> data{std::byte{0x01}, std::byte{0x02}};
    std::size_t offset = data.size() + 1;
    REQUIRE_EQ(decode_uleb128(data, offset).error, VarintError::kTruncated);
    REQUIRE_EQ(offset, data.size() + 1);  // offset is left untouched

    offset = std::numeric_limits<std::size_t>::max();
    REQUIRE_EQ(decode_uleb128(data, offset).error, VarintError::kTruncated);
    REQUIRE_EQ(offset, std::numeric_limits<std::size_t>::max());
}

TEST(decode_expands_overlapping_match) {
    const LzStreams streams = lz_test::make_streams({0x61}, {1}, {12}, {0}, {0}, {0});
    const std::vector<std::byte> decoded = decode_from_streams(streams, lz_test::make_header(16));
    REQUIRE(decoded == std::vector<std::byte>(16, std::byte{0x61}));
}

TEST(decode_copies_non_overlapping_match) {
    const LzStreams streams = lz_test::make_streams({0x61, 0x62, 0x63, 0x64}, {4}, {1}, {3}, {0}, {0});
    const std::vector<std::byte> decoded = decode_from_streams(streams, lz_test::make_header(8));
    REQUIRE(decoded == lz_test::bytes_from("abcdabcd"));
}

TEST(decode_rejects_distance_before_output_start) {
    const LzStreams streams = lz_test::make_streams({}, {0}, {1}, {0}, {0}, {0});
    REQUIRE_EQ(lz_test::expect_error([&] { (void)decode_from_streams(streams, lz_test::make_header(4)); }),
               LzError::kDistanceOutOfRange);
}

TEST(decode_never_wraps_distance_to_zero) {
    // dcode 0xFFFFFF means a distance of 16 MiB, not a wrapped zero.
    const LzStreams streams = lz_test::make_streams({0x61, 0x61, 0x61, 0x61}, {4}, {0}, {0xFF}, {0xFF}, {0xFF});
    REQUIRE_EQ(lz_test::expect_error([&] { (void)decode_from_streams(streams, lz_test::make_header(8)); }),
               LzError::kDistanceOutOfRange);
}

TEST(decode_rejects_distance_beyond_window) {
    const LzStreams streams = lz_test::make_streams({0x61, 0x61, 0x61, 0x61, 0x61, 0x61, 0x61, 0x61}, {8}, {0}, {7},
                                                    {0}, {0});
    DecodeOptions options;
    options.max_window = 4;
    REQUIRE_EQ(lz_test::expect_error([&] { (void)decode_from_streams(streams, lz_test::make_header(16), options); }),
               LzError::kWindowExceeded);
}

TEST(decode_rejects_match_longer_than_remaining) {
    const LzStreams streams = lz_test::make_streams({0x61}, {1}, {5}, {0}, {0}, {0});
    REQUIRE_EQ(lz_test::expect_error([&] { (void)decode_from_streams(streams, lz_test::make_header(2)); }),
               LzError::kLengthExceeded);
}

TEST(decode_rejects_literal_run_overrun) {
    const LzStreams streams = lz_test::make_streams({0x61, 0x62}, {2}, {}, {}, {}, {});
    REQUIRE_EQ(lz_test::expect_error([&] { (void)decode_from_streams(streams, lz_test::make_header(1)); }),
               LzError::kSizeMismatch);
}

TEST(decode_rejects_truncated_value) {
    const LzStreams streams = lz_test::make_streams({}, {255}, {}, {}, {}, {});
    REQUIRE_EQ(lz_test::expect_error([&] { (void)decode_from_streams(streams, lz_test::make_header(100)); }),
               LzError::kTruncated);
}

TEST(decode_rejects_non_canonical_value) {
    const LzStreams streams = lz_test::make_streams({}, {255, 0x80, 0x00}, {}, {}, {}, {});
    REQUIRE_EQ(lz_test::expect_error([&] { (void)decode_from_streams(streams, lz_test::make_header(100)); }),
               LzError::kInvalidValue);
}

TEST(decode_rejects_truncated_match) {
    const LzStreams streams = lz_test::make_streams({0x61}, {1}, {}, {}, {}, {});
    REQUIRE_EQ(lz_test::expect_error([&] { (void)decode_from_streams(streams, lz_test::make_header(2)); }),
               LzError::kTruncated);
}

TEST(decode_rejects_trailing_stream_data) {
    const LzStreams streams = lz_test::make_streams({0x61}, {1, 0}, {}, {}, {}, {});
    REQUIRE_EQ(lz_test::expect_error([&] { (void)decode_from_streams(streams, lz_test::make_header(1)); }),
               LzError::kTrailingData);
}

TEST(encode_rejects_invalid_segment_shift) {
    const std::vector<std::byte> data = lz_test::bytes_from("some data to encode");
    for (const uint8_t shift : {uint8_t{8}, uint8_t{32}, uint8_t{64}, uint8_t{255}}) {
        Config config = fast_config();
        config.segment_shift = shift;
        REQUIRE(lz_test::throws_invalid_argument([&] { (void)encode(data, config); }));
        REQUIRE(lz_test::throws_invalid_argument([&] { (void)make_header(data.size(), config); }));
    }
}

TEST(encode_rejects_invalid_max_window) {
    const std::vector<std::byte> data = lz_test::bytes_from("some data to encode");
    for (const uint32_t window : {0u, kMaxWindow + 1, kMaxWindow * 2}) {
        Config config = fast_config();
        config.max_window = window;
        REQUIRE(lz_test::throws_invalid_argument([&] { (void)encode(data, config); }));
        REQUIRE(lz_test::throws_invalid_argument([&] { (void)make_header(data.size(), config); }));
    }
}

TEST(parse_rejects_invalid_max_window) {
    const std::vector<std::byte> data = lz_test::bytes_from("abcdefgh");
    REQUIRE(lz_test::throws_invalid_argument([&] { (void)parse(data, kFastParams, 0); }));
    REQUIRE(lz_test::throws_invalid_argument([&] { (void)parse(data, kFastParams, kMaxWindow + 1); }));
}

TEST(decode_rejects_invalid_window_option) {
    const LzStreams streams = lz_test::make_streams({}, {}, {}, {}, {}, {});
    DecodeOptions options;
    options.max_window = 0;
    REQUIRE(lz_test::throws_invalid_argument(
        [&] { (void)decode_from_streams(streams, lz_test::make_header(0), options); }));
    options.max_window = kMaxWindow + 1;
    REQUIRE(lz_test::throws_invalid_argument(
        [&] { (void)decode_from_streams(streams, lz_test::make_header(0), options); }));
}

TEST(decode_into_matches_decode_from_streams) {
    const LzStreams streams = lz_test::make_streams({0x61, 0x62, 0x63, 0x64}, {4}, {1}, {3}, {0}, {0});
    const LzHeader header = lz_test::make_header(8);
    std::vector<std::byte> out(header.uncompressed_size);
    REQUIRE_EQ(decode_from_streams_into(streams, header, {}, out), LzError::kNone);
    REQUIRE(out == decode_from_streams(streams, header));
}

TEST(decode_into_rejects_wrong_output_size) {
    const LzStreams streams = lz_test::make_streams({0x61}, {1}, {}, {}, {}, {});
    const LzHeader header = lz_test::make_header(2);
    for (const std::size_t size : {std::size_t{0}, std::size_t{1}, std::size_t{3}}) {
        std::vector<std::byte> out(size);
        REQUIRE_EQ(decode_from_streams_into(streams, header, {}, out), LzError::kSizeMismatch);
    }
}

TEST(decode_into_rejects_invalid_window_option) {
    const LzStreams streams = lz_test::make_streams({}, {}, {}, {}, {}, {});
    const LzHeader header = lz_test::make_header(0);
    std::vector<std::byte> out;
    DecodeOptions options;
    options.max_window = 0;
    REQUIRE_EQ(decode_from_streams_into(streams, header, options, out), LzError::kInvalidValue);
    options.max_window = kMaxWindow + 1;
    REQUIRE_EQ(decode_from_streams_into(streams, header, options, out), LzError::kInvalidValue);
}

TEST(max_window_limits_match_distance) {
    // Two copies of 16 distinct bytes: every cross-copy 4-gram has distance 16,
    // so a 16-byte window still matches and a 4-byte one must break the chain.
    const std::string pattern = "0123456789ABCDEF";
    const std::vector<std::byte> data = lz_test::bytes_from(pattern + pattern);

    Config wide = fast_config();
    wide.max_window = 16;
    const LzStreams wide_streams = encode(data, wide);
    REQUIRE(!wide_streams.view(StreamIndex::kD0).empty());
    REQUIRE(decode_from_streams(wide_streams, make_header(data.size(), wide)) == data);

    Config narrow = fast_config();
    narrow.max_window = 4;
    const LzStreams narrow_streams = encode(data, narrow);
    REQUIRE(narrow_streams.view(StreamIndex::kD0).empty());
    REQUIRE_EQ(stream_hex(narrow_streams, StreamIndex::kLl), std::string("20"));
    REQUIRE(decode_from_streams(narrow_streams, make_header(data.size(), narrow)) == data);
}
