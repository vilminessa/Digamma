// DGLZ2 codec parameters: 24-byte serialisation, defaults and validation.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/dglz2/dglz2.hpp"
#include "digamma/codec/dglz2/params.hpp"
#include "digamma/codec/lz/common.hpp"
#include "digamma/codec/rans/common.hpp"
#include "test.hpp"

using digamma::codec::dglz2::CodecParams;
using digamma::codec::dglz2::decode_params;
using digamma::codec::dglz2::encode_params;
using digamma::codec::dglz2::kCodecParamsSize;
using digamma::codec::dglz2::Status;

// The on-disk block is normative: every field sits at the documented offset.
static_assert(offsetof(CodecParams, version) == 0);
static_assert(offsetof(CodecParams, lanes) == 1);
static_assert(offsetof(CodecParams, rans_scale_bits) == 2);
static_assert(offsetof(CodecParams, flags) == 3);
static_assert(offsetof(CodecParams, segment_shift) == 4);
static_assert(offsetof(CodecParams, min_match) == 5);
static_assert(offsetof(CodecParams, lit_ctx_bits) == 6);
static_assert(offsetof(CodecParams, rep_count) == 7);
static_assert(offsetof(CodecParams, substream_size) == 8);
static_assert(offsetof(CodecParams, max_match) == 12);
static_assert(offsetof(CodecParams, window) == 16);
static_assert(offsetof(CodecParams, parse_mode) == 20);
static_assert(offsetof(CodecParams, dist_mode) == 21);
static_assert(noexcept(digamma::codec::dglz2::params_of(digamma::codec::dglz2::Config{})));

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
    REQUIRE_EQ(params.version, std::uint8_t{3});
    REQUIRE_EQ(params.lanes, digamma::codec::rans::kDefaultLanes);
    REQUIRE_EQ(params.rans_scale_bits, digamma::codec::rans::kScaleBits);
    REQUIRE_EQ(params.min_match, digamma::codec::lz::kMinMatch);
    REQUIRE_EQ(params.substream_size, digamma::codec::lz::kSegmentSize);
    REQUIRE_EQ(params.max_match, digamma::codec::lz::kMaxMatchEnc);
    REQUIRE_EQ(params.rep_count, std::uint8_t{4});
    REQUIRE_EQ(params.lit_ctx_bits, std::uint8_t{3});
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
    REQUIRE_EQ(parsed.lit_ctx_bits, params.lit_ctx_bits);
    REQUIRE_EQ(parsed.rep_count, params.rep_count);
    REQUIRE_EQ(parsed.substream_size, params.substream_size);
    REQUIRE_EQ(parsed.max_match, params.max_match);
    REQUIRE_EQ(parsed.window, params.window);
    REQUIRE_EQ(parsed.parse_mode, params.parse_mode);
    REQUIRE(encode_params(parsed) == encoded);

    CodecParams no_rep = params;
    no_rep.flags = static_cast<std::uint8_t>(no_rep.flags & ~0x02u);
    no_rep.rep_count = 0;
    no_rep.segment_shift = 0;
    no_rep.lanes = 1;
    const CodecParams reparsed = decode_ok(encode_params(no_rep));
    REQUIRE_EQ(reparsed.lanes, std::uint8_t{1});
    REQUIRE_EQ(reparsed.segment_shift, std::uint8_t{0});
    REQUIRE_EQ(reparsed.rep_count, std::uint8_t{0});
}

TEST(params_short_buffer) {
    REQUIRE_EQ(decode_status(std::vector<std::byte>(kCodecParamsSize - 1)), Status::kTruncated);
    REQUIRE_EQ(decode_status({}), Status::kTruncated);
    // Longer blobs are not silently accepted either.
    std::vector<std::byte> long_blob = encode_params(CodecParams{});
    long_blob.push_back(std::byte{0});
    REQUIRE_EQ(decode_status(long_blob), Status::kInvalid);
}

TEST(params_golden_non_default_fields) {
    CodecParams params;
    params.lanes = 4;
    params.flags = digamma::codec::dglz2::kFlagLz;  // REP and LIT_CTX off
    params.segment_shift = 0;
    params.lit_ctx_bits = 0;
    params.rep_count = 0;
    params.max_match = 1u << 16;
    params.window = 1u << 20;
    params.parse_mode = 1;
    const std::vector<std::byte> encoded = encode_params(params);
    const std::vector<std::byte> expected{
        std::byte{0x03}, std::byte{0x04}, std::byte{0x0C}, std::byte{0x01}, std::byte{0x00},
        std::byte{0x03}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
        std::byte{0x01}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x01},
        std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x10}, std::byte{0x00},
        std::byte{0x01}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}};
    REQUIRE(encoded == expected);
    const CodecParams parsed = decode_ok(encoded);
    REQUIRE_EQ(parsed.lanes, std::uint8_t{4});
    REQUIRE_EQ(parsed.segment_shift, std::uint8_t{0});
    REQUIRE_EQ(parsed.window, std::uint32_t{1u << 20});
    REQUIRE_EQ(parsed.parse_mode, std::uint8_t{1});
}

TEST(params_of_maps_the_config) {
    using digamma::codec::dglz2::Config;
    using digamma::codec::dglz2::params_of;
    // kMaxWindow maps to 0 ("no extra limit"), a tighter window is kept.
    REQUIRE_EQ(params_of(Config{}).window, std::uint32_t{0});
    Config tightened;
    tightened.max_window = 1u << 16;
    REQUIRE_EQ(params_of(tightened).window, std::uint32_t{1u << 16});
    REQUIRE_EQ(params_of(Config{}).version, std::uint8_t{3});  // sparse is the default
    REQUIRE_EQ(params_of(Config{}).parse_mode, std::uint8_t{0});
    Config strong;
    strong.max = true;
    REQUIRE_EQ(params_of(strong).parse_mode, std::uint8_t{1});
    // The sparse permission is recorded in the parameter block; the per-block
    // decision stays in the payload header.
    REQUIRE_EQ(params_of(Config{}).flags & digamma::codec::dglz2::kFlagSparseTables,
               digamma::codec::dglz2::kFlagSparseTables);
    Config dense;
    dense.sparse_tables = false;
    REQUIRE_EQ(params_of(dense).flags & digamma::codec::dglz2::kFlagSparseTables,
               std::uint8_t{0});
}

TEST(params_of_version_follows_the_features) {
    using digamma::codec::dglz2::Config;
    using digamma::codec::dglz2::params_of;
    // Sparse tables are the default now: version 3.
    const CodecParams sparse = params_of(Config{});
    REQUIRE_EQ(sparse.version, std::uint8_t{3});
    REQUIRE_EQ(sparse.flags & digamma::codec::dglz2::kFlagSparseTables,
               digamma::codec::dglz2::kFlagSparseTables);
    CodecParams parsed;
    REQUIRE_EQ(decode_params(encode_params(sparse), parsed), Status::kOk);
    REQUIRE_EQ(parsed.version, std::uint8_t{3});
    REQUIRE(parsed.valid());

    // The dense layout stays available and writes a v2 block, so a v2 decoder
    // keeps reading it. Order-1 contexts are a v3 feature, so pin to v2 range.
    Config config;
    config.sparse_tables = false;
    config.lit_ctx_bits = 3;
    const CodecParams dense = params_of(config);
    REQUIRE_EQ(dense.version, std::uint8_t{2});
    REQUIRE_EQ(dense.flags & digamma::codec::dglz2::kFlagSparseTables, std::uint8_t{0});
    REQUIRE_EQ(decode_params(encode_params(dense), parsed), Status::kOk);
    REQUIRE_EQ(parsed.version, std::uint8_t{2});
    REQUIRE(parsed.valid());
}

TEST(params_unknown_version_is_checked_first) {
    std::vector<std::byte> encoded = encode_params(CodecParams{});
    encoded[0] = std::byte{4};
    encoded[22] = std::byte{0x55};  // reserved garbage that an unknown version may reuse
    REQUIRE_EQ(decode_status(encoded), Status::kUnsupported);
}

TEST(params_v2_blocks_stay_readable) {
    // Version 2 is the previous format: the new build must keep reading its
    // own older archives (never compare against kCodecParamsVersion alone).
    // The vector is a real v2 block (flags 0x07, no SPARSE_TABLES), not a v3 one
    // with only the version byte changed.
    const std::vector<std::byte> encoded{
        std::byte{0x02}, std::byte{0x08}, std::byte{0x0C}, std::byte{0x07}, std::byte{0x10},
        std::byte{0x03}, std::byte{0x03}, std::byte{0x04}, std::byte{0x00}, std::byte{0x00},
        std::byte{0x01}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x10},
        std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
        std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}};
    CodecParams parsed;
    REQUIRE_EQ(decode_params(encoded, parsed), Status::kOk);
    REQUIRE_EQ(parsed.version, std::uint8_t{2});
    REQUIRE_EQ(parsed.lit_ctx_bits, std::uint8_t{3});
    REQUIRE_EQ(parsed.flags & digamma::codec::dglz2::kFlagSparseTables, std::uint8_t{0});

    // A version outside [2, 3] is a later format, not corruption.
    std::vector<std::byte> later = encoded;
    later[0] = std::byte{4};
    REQUIRE_EQ(decode_status(later), Status::kUnsupported);
}

TEST(params_v2_with_sparse_flag_is_accepted) {
    // SPARSE_TABLES is not tied to the parameter version (docs/DGLZ2.md §3):
    // the decoder checks that the bit is known, not the version, so a v2
    // parameter block carrying it stays valid. (Order-1 lit_ctx_bits is the
    // one thing v2 still rejects.)
    std::vector<std::byte> encoded = encode_params(CodecParams{});
    encoded[0] = std::byte{2};
    const CodecParams parsed = decode_ok(encoded);
    REQUIRE_EQ(parsed.version, std::uint8_t{2});
    REQUIRE((parsed.flags & digamma::codec::dglz2::kFlagSparseTables) != 0);
    REQUIRE(parsed.valid());

    // The v2 LIT limit still applies: 4 context bits need v3.
    encoded[6] = std::byte{4};
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);
}

TEST(params_reserved_field) {
    std::vector<std::byte> encoded = encode_params(CodecParams{});
    encoded[22] = std::byte{1};
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);
}

TEST(params_flags) {
    std::vector<std::byte> encoded = encode_params(CodecParams{});
    encoded[3] = std::byte{0};  // LZ flag missing
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);

    encoded = encode_params(CodecParams{});
    encoded[3] = std::byte{0x10};  // unknown bit 4: a later version, not corruption
    REQUIRE_EQ(decode_status(encoded), Status::kUnsupported);
}

TEST(params_lanes_scale_shift) {
    std::vector<std::byte> encoded = encode_params(CodecParams{});
    encoded[1] = std::byte{0};
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);
    encoded[1] = std::byte{33};
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);

    encoded = encode_params(CodecParams{});
    encoded[2] = std::byte{13};
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);

    encoded = encode_params(CodecParams{});
    encoded[4] = std::byte{8};
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);
}

TEST(params_lit_ctx_and_rep_fields) {
    // v3 allows lit_ctx_bits 4..8 (order-1 contexts), with and without the
    // sparse-tables flag; 9 is out of range. The flag is masked first: the
    // CodecParams default already carries it.
    for (const std::uint8_t sparse : {std::uint8_t{0}, std::uint8_t{0x08}}) {
        for (const std::uint8_t bits : {std::uint8_t{4}, std::uint8_t{8}}) {
            std::vector<std::byte> encoded = encode_params(CodecParams{});
            encoded[3] = static_cast<std::byte>(
                (std::to_integer<std::uint8_t>(encoded[3]) & ~0x08u) | sparse);
            encoded[6] = std::byte{bits};
            REQUIRE_EQ(decode_status(encoded), Status::kOk);
        }
        std::vector<std::byte> encoded = encode_params(CodecParams{});
        encoded[3] = static_cast<std::byte>(
            (std::to_integer<std::uint8_t>(encoded[3]) & ~0x08u) | sparse);
        encoded[6] = std::byte{9};
        REQUIRE_EQ(decode_status(encoded), Status::kInvalid);
    }
    // The same field is still limited to 3 bits on a v2 block.
    std::vector<std::byte> v2 = encode_params(CodecParams{});
    v2[0] = std::byte{2};
    v2[6] = std::byte{4};
    REQUIRE_EQ(decode_status(v2), Status::kInvalid);

    std::vector<std::byte> encoded = encode_params(CodecParams{});
    encoded[7] = std::byte{3};  // rep_count != 4 while REP is on
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);

    encoded = encode_params(CodecParams{});
    encoded[3] = std::byte{0x05};  // REP off but rep_count still 4
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);
}

TEST(params_reserved_features) {
    std::vector<std::byte> encoded = encode_params(CodecParams{});
    encoded[21] = std::byte{1};  // dist_mode = SLOT
    REQUIRE_EQ(decode_status(encoded), Status::kUnsupported);

    encoded = encode_params(CodecParams{});
    encoded[20] = std::byte{2};  // parse_mode
    REQUIRE_EQ(decode_status(encoded), Status::kInvalid);
}

TEST(config_validate_parse_mode_and_optimal_window) {
    using digamma::codec::dglz2::Config;
    using digamma::codec::dglz2::ParseMode;

    Config config;
    REQUIRE_EQ(config.validate(), Status::kOk);

    config = Config{};
    config.parse_mode = ParseMode::kAuto;
    REQUIRE_EQ(config.validate(), Status::kOk);
    config.parse_mode = ParseMode::kGreedy;
    REQUIRE_EQ(config.validate(), Status::kOk);
    config.parse_mode = ParseMode::kOptimal;
    REQUIRE_EQ(config.validate(), Status::kOk);

    config = Config{};
    config.parse_mode = static_cast<ParseMode>(std::uint8_t{3});
    REQUIRE_EQ(config.validate(), Status::kInvalid);
    config.parse_mode = static_cast<ParseMode>(std::uint8_t{255});
    REQUIRE_EQ(config.validate(), Status::kInvalid);

    config = Config{};
    config.optimal_window = 64;
    REQUIRE_EQ(config.validate(), Status::kOk);
    config.optimal_window = 65536;
    REQUIRE_EQ(config.validate(), Status::kOk);

    // 0 was silently clamped by parse_optimal() before; Config::validate() now
    // rejects it so invalid configs fail fast instead of being coerced.
    config.optimal_window = 0;
    REQUIRE_EQ(config.validate(), Status::kInvalid);
    config.optimal_window = 63;
    REQUIRE_EQ(config.validate(), Status::kInvalid);
    config.optimal_window = 65537;
    REQUIRE_EQ(config.validate(), Status::kInvalid);

    // Default config remains valid.
    REQUIRE_EQ(Config{}.validate(), Status::kOk);
}
