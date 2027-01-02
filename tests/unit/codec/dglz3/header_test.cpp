// DGLZ3 payload header (v3): 24-byte serialisation and validation.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "digamma/codec/detail/dglz3/streams.hpp"
#include "test.hpp"

using digamma::codec::dglz3::BlockHeader;
using digamma::codec::dglz3::decode_block_header;
using digamma::codec::dglz3::encode_block_header;
using digamma::codec::dglz3::kHeaderSize;

namespace {

BlockHeader decode_ok(std::span<const std::byte> data) {
    const std::optional<BlockHeader> header = decode_block_header(data);
    REQUIRE(header.has_value());
    return *header;
}

}  // namespace

TEST(header_roundtrip) {
    BlockHeader header;
    header.version = 3;
    header.flags = digamma::codec::dglz3::kHdrFlagWindowBlock | digamma::codec::dglz3::kHdrFlagLitCtx |
                   digamma::codec::dglz3::kHdrFlagRep | digamma::codec::dglz3::kHdrFlagSparseTables;
    header.uncompressed_size = 123456;
    header.segment_shift = 16;
    header.stream_mask = 0x3F;
    header.num_segments = digamma::codec::dglz3::num_segments(header.uncompressed_size, header.segment_shift);
    header.dist_extra_size = 789;

    const std::vector<std::byte> encoded = encode_block_header(header);
    REQUIRE_EQ(encoded.size(), kHeaderSize);

    const BlockHeader parsed = decode_ok(encoded);
    REQUIRE_EQ(parsed.version, header.version);
    REQUIRE_EQ(parsed.flags, header.flags);
    REQUIRE_EQ(parsed.uncompressed_size, header.uncompressed_size);
    REQUIRE_EQ(parsed.segment_shift, header.segment_shift);
    REQUIRE_EQ(parsed.stream_mask, header.stream_mask);
    REQUIRE_EQ(parsed.num_segments, header.num_segments);
    REQUIRE_EQ(parsed.dist_extra_size, header.dist_extra_size);
    REQUIRE(encode_block_header(parsed) == encoded);
}

TEST(header_roundtrip_single_segment) {
    BlockHeader header;
    header.version = 3;
    header.flags = digamma::codec::dglz3::kHdrFlagWindowBlock;
    header.uncompressed_size = 100;
    header.segment_shift = 0;
    header.stream_mask = 0x01;
    header.num_segments = 1;
    header.dist_extra_size = 0;

    const BlockHeader parsed = decode_ok(encode_block_header(header));
    REQUIRE_EQ(parsed.segment_shift, std::uint8_t{0});
    REQUIRE_EQ(parsed.num_segments, std::uint32_t{1});
    REQUIRE_EQ(parsed.dist_extra_size, std::uint32_t{0});
}

TEST(header_short_buffer) {
    REQUIRE(!decode_block_header(std::span<const std::byte>{}).has_value());
    REQUIRE(!decode_block_header(std::vector<std::byte>(kHeaderSize - 1)).has_value());
}

TEST(header_invalid_version_flags_reserved) {
    BlockHeader header;
    header.num_segments = 1;
    header.segment_shift = 0;
    std::vector<std::byte> encoded = encode_block_header(header);

    std::vector<std::byte> bad = encoded;
    bad[0] = std::byte{2};
    REQUIRE(!decode_block_header(bad).has_value());

    bad = encoded;
    bad[1] = std::byte{0x20};  // unknown flag bit
    REQUIRE(!decode_block_header(bad).has_value());

    bad = encoded;
    bad[2] = std::byte{1};  // reserved0
    REQUIRE(!decode_block_header(bad).has_value());

    bad = encoded;
    bad[10] = std::byte{1};  // reserved1
    REQUIRE(!decode_block_header(bad).has_value());

    bad = encoded;
    bad[20] = std::byte{1};  // reserved2
    REQUIRE(!decode_block_header(bad).has_value());
}

TEST(header_invalid_shift_or_segments) {
    BlockHeader header;
    header.uncompressed_size = 70000;
    header.segment_shift = 16;
    header.num_segments = digamma::codec::dglz3::num_segments(header.uncompressed_size, header.segment_shift);
    std::vector<std::byte> encoded = encode_block_header(header);

    std::vector<std::byte> bad = encoded;
    bad[8] = std::byte{15};  // unsupported shift
    REQUIRE(!decode_block_header(bad).has_value());

    bad = encoded;
    bad[12] = std::byte{1};  // inconsistent num_segments (should be 2)
    bad[13] = std::byte{0};
    bad[14] = std::byte{0};
    bad[15] = std::byte{0};
    REQUIRE(!decode_block_header(bad).has_value());
}

TEST(header_num_segments_helpers) {
    using digamma::codec::dglz3::num_segments;
    using digamma::codec::dglz3::segment_of;
    REQUIRE_EQ(num_segments(0, 16), std::uint32_t{1});
    REQUIRE_EQ(num_segments(1, 16), std::uint32_t{1});
    REQUIRE_EQ(num_segments(65536, 16), std::uint32_t{1});
    REQUIRE_EQ(num_segments(65537, 16), std::uint32_t{2});
    REQUIRE_EQ(num_segments(123456, 0), std::uint32_t{1});

    REQUIRE_EQ(segment_of(0, 16), std::uint32_t{0});
    REQUIRE_EQ(segment_of(65535, 16), std::uint32_t{0});
    REQUIRE_EQ(segment_of(65536, 16), std::uint32_t{1});
    REQUIRE_EQ(segment_of(42, 0), std::uint32_t{0});
}
