// DGLZ codec parameters: 24-byte serialisation, defaults and validation.

#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

#include "digamma/codec/dglz/dglz.hpp"
#include "digamma/codec/dglz/params.hpp"
#include "digamma/codec/lz/common.hpp"
#include "digamma/codec/rans/common.hpp"
#include "test.hpp"

using digamma::codec::dglz::CodecParams;
using digamma::codec::dglz::decode_params;
using digamma::codec::dglz::encode_params;
using digamma::codec::dglz::kCodecParamsSize;
using digamma::codec::dglz::Status;

// The on-disk block is normative: every field sits at the documented offset.
static_assert(offsetof(CodecParams, version) == 0);
static_assert(offsetof(CodecParams, lanes) == 1);
static_assert(offsetof(CodecParams, rans_scale_bits) == 2);
static_assert(offsetof(CodecParams, flags) == 3);
static_assert(offsetof(CodecParams, segment_shift) == 4);
static_assert(offsetof(CodecParams, min_match) == 5);
static_assert(offsetof(CodecParams, substream_size) == 8);
static_assert(offsetof(CodecParams, max_match) == 12);
static_assert(offsetof(CodecParams, window) == 16);
static_assert(offsetof(CodecParams, reserved) == 20);
static_assert(noexcept(digamma::codec::dglz::params_of(digamma::codec::dglz::Config{})));

namespace {

CodecParams decode_ok(std::span<const std::byte> data) {
    CodecParams params;
    REQUIRE_EQ(decode_params(data, params), Status::kOk);
    return params;
}

Status decode_status(const std::vector<std::byte>& data) {
    CodecParams params;
    return decode_params(data, params);
}

}  // namespace

TEST(params_defaults_match_the_codec_modules) {
    const CodecParams params;
    REQUIRE(params.valid());
    REQUIRE_EQ(params.lanes, digamma::codec::rans::kDefaultLanes);
    REQUIRE_EQ(params.rans_scale_bits, digamma::codec::rans::kScaleBits);
    REQUIRE_EQ(params.min_match, digamma::codec::lz::kMinMatch);
    REQUIRE_EQ(params.substream_size, digamma::codec::lz::kSegmentSize);
    REQUIRE_EQ(params.max_match, digamma::codec::lz::kMaxMatchEnc);
    REQUIRE(params.window <= digamma::codec::lz::kMaxWindow);
}

TEST(params_roundtrip) {
    const CodecParams params;
    const std::vector<std::byte> encoded = encode_params(params);
    REQUIRE_EQ(encoded.size(), kCodecParamsSize);
    const CodecParams parsed = decode_ok(encoded);
    REQUIRE_EQ(parsed.version, params.version);
    REQUIRE_EQ(parsed.lanes, params.lanes);
    REQUIRE_EQ(parsed.rans_scale_bits, params.rans_scale_bits);
    REQUIRE_EQ(parsed.flags, params.flags);
    REQUIRE_EQ(parsed.segment_shift, params.segment_shift);
    REQUIRE_EQ(parsed.min_match, params.min_match);
    REQUIRE_EQ(parsed.substream_size, params.substream_size);
    REQUIRE_EQ(parsed.max_match, params.max_match);
    REQUIRE_EQ(parsed.window, params.window);
    REQUIRE(encode_params(parsed) == encoded);

    CodecParams one_lane = params;
    one_lane.lanes = 1;
    one_lane.segment_shift = 0;
    REQUIRE(decode_ok(encode_params(one_lane)).lanes == 1);
    REQUIRE(decode_ok(encode_params(one_lane)).segment_shift == 0);
}

TEST(params_short_buffer) {
    REQUIRE_EQ(decode_status(std::vector<std::byte>(kCodecParamsSize - 1)), Status::kTruncated);
    REQUIRE_EQ(decode_status({}), Status::kTruncated);
}

TEST(params_extra_bytes_are_rejected) {
    // v1 is exactly 24 bytes, like v2: a longer blob is not silently accepted.
    std::vector<std::byte> encoded = encode_params(CodecParams{});
    encoded.push_back(std::byte{0});
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);
}

TEST(params_encode_rejects_reserved) {
    // reserved is decode-only: a non-zero value would be silently lost.
    CodecParams params;
    params.reserved = 1;
    std::vector<std::byte> out;
    REQUIRE_EQ(encode_params(params, out), Status::kInvalid);
    REQUIRE(out.empty());

    bool threw = false;
    try {
        (void)encode_params(params);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    REQUIRE(threw);
}

TEST(params_golden_non_default_fields) {
    CodecParams params;
    params.lanes = 4;
    params.segment_shift = 0;
    params.max_match = 1u << 16;
    params.window = 1u << 20;
    const std::vector<std::byte> encoded = encode_params(params);
    const std::vector<std::byte> expected{
        std::byte{0x01}, std::byte{0x04}, std::byte{0x0C}, std::byte{0x01}, std::byte{0x00},
        std::byte{0x03}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
        std::byte{0x01}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x01},
        std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x10}, std::byte{0x00},
        std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}};
    REQUIRE(encoded == expected);
    REQUIRE(decode_ok(encoded).lanes == 4);
    REQUIRE(decode_ok(encoded).segment_shift == 0);
    REQUIRE(decode_ok(encoded).window == (1u << 20));
}

TEST(params_unknown_version) {
    std::vector<std::byte> encoded = encode_params(CodecParams{});
    encoded[0] = std::byte{2};
    REQUIRE_EQ(decode_status(encoded), Status::kUnsupported);
}

TEST(params_reserved_fields) {
    std::vector<std::byte> encoded = encode_params(CodecParams{});
    encoded[6] = std::byte{1};  // reserved0
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);

    encoded = encode_params(CodecParams{});
    encoded[20] = std::byte{1};  // reserved1
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);
}

TEST(params_lanes) {
    std::vector<std::byte> encoded = encode_params(CodecParams{});
    encoded[1] = std::byte{0};
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);
    encoded[1] = std::byte{33};
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);
}

TEST(params_scale_flags_shift) {
    std::vector<std::byte> encoded = encode_params(CodecParams{});
    encoded[2] = std::byte{13};  // scale bits
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);

    encoded = encode_params(CodecParams{});
    encoded[3] = std::byte{0};  // LZ flag missing
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);
    encoded[3] = std::byte{3};  // reserved flag set
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);

    encoded = encode_params(CodecParams{});
    encoded[4] = std::byte{8};  // segment shift
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);
}

TEST(params_match_limits) {
    std::vector<std::byte> encoded = encode_params(CodecParams{});
    encoded[5] = std::byte{4};  // min_match above the decoder floor
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);

    encoded = encode_params(CodecParams{});
    encoded[8] = std::byte{1};  // substream size 65537
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);

    encoded = encode_params(CodecParams{});
    encoded[12] = std::byte{0};  // max_match = 0
    encoded[13] = std::byte{0};
    encoded[14] = std::byte{0};
    encoded[15] = std::byte{0};
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);

    encoded = encode_params(CodecParams{});
    encoded[16] = std::byte{1};  // window = 16 MiB + 1
    encoded[19] = std::byte{1};
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);
}
