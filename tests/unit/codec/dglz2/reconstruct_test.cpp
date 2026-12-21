// Reconstruction seam tests: hand-built token streams go through
// dglz2::reconstruct, so the REP move-to-front rule, the malformed-stream
// statuses and the entropy/reconstruction seam are checked directly.

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <string>
#include <vector>

#include "dglz2_test_support.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"
#include "digamma/codec/detail/dglz2/token_block.hpp"
#include "digamma/codec/detail/dglz2/streams.hpp"

namespace {

using dglz2_test::bytes_from;
using dglz2_test::compress_ok;
using dglz2_test::Config;
using dglz2_test::decompress_ok;
using dglz2_test::layout_of;
using dglz2_test::mixed_bytes;
using dglz2_test::params_of;
using dglz2_test::Status;
using digamma::codec::dglz2::decode_token_streams;
using digamma::codec::dglz2::kFormatVersion;
using digamma::codec::dglz2::kHdrFlagRep;
using digamma::codec::dglz2::num_segments;
using digamma::codec::dglz2::reconstruct;
using digamma::codec::dglz2::StreamIndex;
using digamma::codec::dglz2::TokenBlock;

TokenBlock make_block(std::uint32_t size, std::uint8_t flags) {
    TokenBlock block;
    block.header.version = kFormatVersion;
    block.header.flags = flags;
    block.header.uncompressed_size = size;
    block.header.segment_shift = 0;
    block.header.num_segments = num_segments(size, 0);
    block.streams.resize_segments(block.header.num_segments);
    return block;
}

void set_stream(TokenBlock& block, StreamIndex index, std::initializer_list<std::uint8_t> values) {
    std::vector<std::byte>& data = block.streams.stream(index);
    data.clear();
    for (const std::uint8_t value : values) {
        data.push_back(static_cast<std::byte>(value));
    }
}

Status reconstruct_status(const TokenBlock& block, const std::vector<std::byte>& expected) {
    std::vector<std::byte> out;
    const Status status = reconstruct(block, digamma::codec::dglz2::CodecParams{}, out);
    if (status == Status::kOk && !expected.empty()) {
        REQUIRE(out == expected);
    }
    return status;
}

// True when the ML stream of the payload holds a zero value, i.e. a match of
// length 3.
bool has_short_match(const std::vector<std::byte>& payload, std::uint32_t size) {
    TokenBlock block;
    REQUIRE_EQ(decode_token_streams(payload, size, params_of(Config{}), block), Status::kOk);
    const std::span<const std::byte> ml = block.streams.view(StreamIndex::kMl);
    std::size_t cursor = 0;
    while (cursor < ml.size()) {
        const std::uint8_t first = std::to_integer<std::uint8_t>(ml[cursor++]);
        if (first == 0) {
            return true;
        }
        if (first == 255) {
            // Skip the LEB128 tail; the total is 255 + value, never zero.
            while (cursor < ml.size() && (std::to_integer<std::uint8_t>(ml[cursor++]) & 0x80u) != 0) {
            }
        }
    }
    return false;
}

}  // namespace

TEST(short_rep_matches_are_expanded_when_rep_is_dropped) {
    // "abcdefgh" then a 7-byte match at distance 8, then a 3-byte match at the
    // same distance: only a repeated match can be that short.
    const std::vector<std::byte> data = bytes_from("abcdefghabcdefgXabcY");

    Config forced;
    forced.adaptive = false;
    forced.lit_ctx_bits = 0;
    REQUIRE(has_short_match(compress_ok(data, forced), static_cast<std::uint32_t>(data.size())));

    // The trial drops REP for this tiny block; then no 3-byte match may remain
    // (a new-distance match is at least 4 bytes, §5.1).
    Config automatic;
    automatic.lit_ctx_bits = 0;
    const std::vector<std::byte> payload = compress_ok(data, automatic);
    REQUIRE((layout_of(payload, 0).header_flags & kHdrFlagRep) == 0);
    REQUIRE(!has_short_match(payload, static_cast<std::uint32_t>(data.size())));
    REQUIRE(decompress_ok(payload, static_cast<std::uint32_t>(data.size()), params_of(automatic)) == data);
}

TEST(reconstruct_rep_mtf_rule) {
    // Ten literals, then three new distances (5, 7, 9) followed by REP codes
    // 3, 2 and 1. Move-to-front turns them into distances 1, 7 and 1.
    TokenBlock block = make_block(34, kHdrFlagRep);
    set_stream(block, StreamIndex::kLit, {'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j'});
    set_stream(block, StreamIndex::kLl, {10, 0, 0, 0, 0, 0});  // one run before every match
    set_stream(block, StreamIndex::kMl, {1, 1, 1, 1, 1, 1});  // six matches of length 4
    set_stream(block, StreamIndex::kRep, {4, 4, 4, 3, 2, 1});
    set_stream(block, StreamIndex::kD0, {4, 6, 8});           // distances 5, 7, 9
    set_stream(block, StreamIndex::kD1, {0, 0, 0});
    set_stream(block, StreamIndex::kD2, {0, 0, 0});

    std::string expected = "abcdefghij";
    expected += "fghi";  // new distance 5 from position 10
    expected += "hijf";  // new distance 7
    expected += "jfgh";  // new distance 9
    expected += "hhhh";  // code 3 -> rep[3] = 1 (MTF)
    expected += "fghh";  // code 2 -> rep[2] = 7 (MTF)
    expected += "hhhh";  // code 1 -> rep[1] = 1 (MTF)
    const std::vector<std::byte> expected_bytes = bytes_from(expected);
    std::vector<std::byte> actual;
    REQUIRE_EQ(reconstruct(block, digamma::codec::dglz2::CodecParams{}, actual), Status::kOk);
    REQUIRE(actual == expected_bytes);
}

TEST(reconstruct_bad_rep_code_is_corrupt) {
    TokenBlock block = make_block(8, kHdrFlagRep);
    set_stream(block, StreamIndex::kLit, {'a', 'b', 'c', 'd'});
    set_stream(block, StreamIndex::kLl, {4});
    set_stream(block, StreamIndex::kMl, {1});
    set_stream(block, StreamIndex::kRep, {5});
    REQUIRE_EQ(reconstruct_status(block, {}), Status::kCorrupt);
}

TEST(reconstruct_distance_out_of_range) {
    // A match at position 0 can never have a distance.
    TokenBlock block = make_block(4, kHdrFlagRep);
    set_stream(block, StreamIndex::kLl, {0});
    set_stream(block, StreamIndex::kMl, {1});
    set_stream(block, StreamIndex::kRep, {0});  // rep[0] = 1 > position 0
    REQUIRE_EQ(reconstruct_status(block, {}), Status::kCorrupt);
}

TEST(reconstruct_window_exceeded) {
    TokenBlock block = make_block(10, kHdrFlagRep);
    set_stream(block, StreamIndex::kLit, {'a', 'b', 'c', 'd', 'e', 'f'});
    set_stream(block, StreamIndex::kLl, {6});
    set_stream(block, StreamIndex::kMl, {1});
    set_stream(block, StreamIndex::kRep, {4});
    set_stream(block, StreamIndex::kD0, {4});  // distance 5
    set_stream(block, StreamIndex::kD1, {0});
    set_stream(block, StreamIndex::kD2, {0});

    digamma::codec::dglz2::CodecParams params;
    params.window = 2;  // smaller than the distance
    std::vector<std::byte> out;
    REQUIRE_EQ(reconstruct(block, params, out), Status::kCorrupt);

    params.window = 0;
    REQUIRE_EQ(reconstruct(block, params, out), Status::kOk);
}

TEST(reconstruct_truncated_stream_is_corrupt) {
    // The literal run claims 8 bytes but LIT holds 4: the entropy layer
    // already succeeded, so this is corrupt data, not a truncated payload.
    TokenBlock block = make_block(8, 0);
    set_stream(block, StreamIndex::kLit, {'a', 'b', 'c', 'd'});
    set_stream(block, StreamIndex::kLl, {8});
    REQUIRE_EQ(reconstruct_status(block, {}), Status::kCorrupt);
}

TEST(seam_token_streams_match_the_directory) {
    const std::vector<std::byte> data = mixed_bytes();
    const Config config;
    const auto params = params_of(config);
    const std::vector<std::byte> payload = compress_ok(data, config);

    TokenBlock block;
    REQUIRE_EQ(decode_token_streams(payload, static_cast<std::uint32_t>(data.size()), params, block),
               Status::kOk);

    // Every stream's segment table adds up to the stream itself.
    for (std::size_t index = 0; index < digamma::codec::dglz2::kStreamCount; ++index) {
        const auto stream = static_cast<StreamIndex>(index);
        std::uint64_t total = 0;
        for (const std::uint32_t size : block.streams.segments(stream)) {
            total += size;
        }
        REQUIRE_EQ(static_cast<std::uint64_t>(block.streams.view(stream).size()), total);
    }

    std::vector<std::byte> out;
    REQUIRE_EQ(reconstruct(block, params, out), Status::kOk);
    REQUIRE(out == data);
}
