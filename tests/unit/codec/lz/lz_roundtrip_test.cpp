// LZ-level round trips: encode -> header -> decode_from_streams must reproduce
// the input, and the per-segment bookkeeping must stay consistent.

#include <cstdint>
#include <string>
#include <vector>

#include "lz_test_support.hpp"

namespace {

using digamma::codec::lz::Config;
using digamma::codec::lz::decode_from_streams;
using digamma::codec::lz::decode_header;
using digamma::codec::lz::encode;
using digamma::codec::lz::encode_header;
using digamma::codec::lz::fast_config;
using digamma::codec::lz::kLzHeaderSize;
using digamma::codec::lz::kStreamCount;
using digamma::codec::lz::LzHeader;
using digamma::codec::lz::LzStreams;
using digamma::codec::lz::make_header;
using digamma::codec::lz::max_config;
using digamma::codec::lz::StreamIndex;

std::vector<std::byte> random_bytes(std::size_t count, uint32_t seed) {
    std::vector<std::byte> out;
    out.reserve(count);
    uint32_t state = seed;
    for (std::size_t index = 0; index < count; ++index) {
        state = state * 1664525u + 1013904223u;
        out.push_back(static_cast<std::byte>(state >> 24));
    }
    return out;
}

std::vector<std::byte> text_bytes(std::size_t count) {
    const std::string unit = "the quick brown fox jumps over the lazy dog. ";
    std::string text;
    text.reserve(count + unit.size());
    while (text.size() < count) {
        text.append(unit);
    }
    text.resize(count);
    return lz_test::bytes_from(text);
}

void roundtrip(const std::vector<std::byte>& data, const Config& config) {
    const LzStreams streams = encode(data, config);
    const LzHeader header = make_header(data.size(), config);

    const std::vector<std::byte> serialized = encode_header(header);
    REQUIRE_EQ(serialized.size(), kLzHeaderSize);
    const auto parsed = decode_header(serialized);
    REQUIRE(parsed.has_value());
    REQUIRE_EQ(parsed->uncompressed_size, header.uncompressed_size);
    REQUIRE_EQ(parsed->segment_shift, header.segment_shift);
    REQUIRE_EQ(parsed->num_segments, header.num_segments);

    const std::vector<std::byte> decoded = decode_from_streams(streams, *parsed);
    REQUIRE_EQ(decoded.size(), data.size());
    REQUIRE(decoded == data);

    // Every stream's segment table has one entry per segment and adds up to
    // the raw stream length.
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        const auto stream = static_cast<StreamIndex>(index);
        REQUIRE_EQ(streams.segments(stream).size(), static_cast<std::size_t>(header.num_segments));
        uint64_t total = 0;
        for (const uint32_t size : streams.segments(stream)) {
            total += size;
        }
        REQUIRE_EQ(static_cast<uint64_t>(streams.view(stream).size()), total);
    }
}

}  // namespace

TEST(roundtrip_empty) {
    roundtrip({}, fast_config());
}

TEST(roundtrip_single_byte) {
    roundtrip({std::byte{0x00}}, fast_config());
    roundtrip({std::byte{0xFF}}, max_config());
}

TEST(roundtrip_abc_repeated) {
    const std::vector<std::byte> data = lz_test::bytes_from("abcabcabcabc");
    roundtrip(data, fast_config());
}

TEST(roundtrip_abc_thousand) {
    std::string text;
    for (int index = 0; index < 1000; ++index) {
        text.append("abc");
    }
    roundtrip(lz_test::bytes_from(text), fast_config());
    roundtrip(lz_test::bytes_from(text), max_config());
}

TEST(roundtrip_repeated_byte) {
    roundtrip(std::vector<std::byte>(1024, std::byte{0x61}), fast_config());
    roundtrip(std::vector<std::byte>(1024, std::byte{0x61}), max_config());
}

TEST(roundtrip_random_64k) {
    roundtrip(random_bytes(64 * 1024, 0xC0FFEEu), fast_config());
}

TEST(roundtrip_text) {
    roundtrip(text_bytes(5000), fast_config());
    roundtrip(text_bytes(5000), max_config());
}

TEST(roundtrip_repetitive_pattern) {
    std::vector<std::byte> data;
    for (std::size_t index = 0; index < 10000; ++index) {
        data.push_back(static_cast<std::byte>("0123456"[index % 7]));
    }
    roundtrip(data, fast_config());
}

TEST(roundtrip_multi_segment) {
    std::vector<std::byte> data = text_bytes(100000);
    const std::vector<std::byte> noise = random_bytes(100000, 42);
    data.insert(data.end(), noise.begin(), noise.end());
    REQUIRE(data.size() > 64 * 1024);

    Config config = fast_config();
    config.segment_shift = 16;
    roundtrip(data, config);
}

TEST(roundtrip_single_segment_mode) {
    std::vector<std::byte> data = text_bytes(70000);
    Config config = fast_config();
    config.segment_shift = 0;
    roundtrip(data, config);
}

TEST(tokens_belong_to_the_segment_of_their_start) {
    // One match starts at position 1 and spans into the second segment; all of
    // its bytes must still be booked to segment 0.
    const std::vector<std::byte> data(100000, std::byte{0x61});
    Config config = fast_config();
    config.segment_shift = 16;
    const LzStreams streams = encode(data, config);

    REQUIRE_EQ(streams.segments(StreamIndex::kMl).size(), std::size_t{2});
    REQUIRE_EQ(streams.segments(StreamIndex::kLit)[0], 1u);
    REQUIRE_EQ(streams.segments(StreamIndex::kLit)[1], 0u);
    REQUIRE_EQ(streams.segments(StreamIndex::kLl)[0], 1u);
    REQUIRE_EQ(streams.segments(StreamIndex::kLl)[1], 0u);
    REQUIRE_EQ(streams.segments(StreamIndex::kMl)[0],
               static_cast<uint32_t>(digamma::codec::lz::lz_value_size(99999 - digamma::codec::lz::kMinMatch)));
    REQUIRE_EQ(streams.segments(StreamIndex::kMl)[1], 0u);
    REQUIRE_EQ(streams.segments(StreamIndex::kD0)[0], 1u);
    REQUIRE_EQ(streams.segments(StreamIndex::kD0)[1], 0u);
}

TEST(encode_is_deterministic) {
    const std::vector<std::byte> data = random_bytes(20000, 7);
    const LzStreams first = encode(data, max_config());
    const LzStreams second = encode(data, max_config());
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        const auto stream = static_cast<StreamIndex>(index);
        REQUIRE(first.stream(stream) == second.stream(stream));
        REQUIRE(first.segments(stream) == second.segments(stream));
    }
}
