// Error paths: descriptor, frame and decoder validation.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "test_util.hpp"

using digamma::codec::rans::decode;
using digamma::codec::rans::Descriptor;
using digamma::codec::rans::encode;
using digamma::codec::rans::EncoderOutput;
using digamma::codec::rans::FrameView;
using digamma::codec::rans::FrequencyTable;
using digamma::codec::rans::kDefaultParams;
using digamma::codec::rans::kDescriptorSize;
using digamma::codec::rans::kLowerBound;
using digamma::codec::rans::kScale;
using digamma::codec::rans::CoderParams;
using digamma::codec::rans::read_descriptor;
using digamma::codec::rans::read_frame;
using digamma::codec::rans::Status;
using digamma::codec::rans::write_descriptor;
using digamma::codec::rans::write_frame;

namespace {

constexpr std::size_t kVersionOffset = 4;
constexpr std::size_t kLanesOffset = 5;
constexpr std::size_t kScaleBitsOffset = 6;
constexpr std::size_t kFlagsOffset = 7;
constexpr std::size_t kReservedOffset = 8;
constexpr std::size_t kFreqOffset = 10;

FrequencyTable v2_table() {
    return rans_test::table_of({{'a', 2048}, {'b', 683}, {'n', 1365}});
}

std::vector<std::byte> valid_descriptor() {
    const Descriptor descriptor{8, rans_test::uniform_table()};
    std::vector<std::byte> bytes;
    REQUIRE_EQ(write_descriptor(descriptor, bytes), Status::kOk);
    return bytes;
}

void expect_descriptor_invalid(const std::vector<std::byte>& bytes) {
    Descriptor parsed;
    std::size_t consumed = 0;
    REQUIRE_EQ(read_descriptor(bytes, parsed, consumed), Status::kInvalid);
}

std::vector<std::byte> valid_frame(std::uint32_t& state) {
    EncoderOutput encoded;
    REQUIRE_EQ(encode(rans_test::bytes_of("banana"), v2_table(), kDefaultParams, 1, encoded),
               Status::kOk);
    state = encoded.state[0];
    std::vector<std::byte> bytes;
    REQUIRE_EQ(write_frame(encoded, 6, bytes), Status::kOk);
    return bytes;
}

}  // namespace

TEST(rans_descriptor_roundtrip) {
    const Descriptor descriptor{3, rans_test::uniform_table()};
    std::vector<std::byte> bytes;
    REQUIRE_EQ(write_descriptor(descriptor, bytes), Status::kOk);
    REQUIRE_EQ(bytes.size(), kDescriptorSize);

    Descriptor parsed;
    std::size_t consumed = 0;
    REQUIRE_EQ(read_descriptor(bytes, parsed, consumed), Status::kOk);
    REQUIRE_EQ(consumed, kDescriptorSize);
    REQUIRE_EQ(parsed.lanes, std::uint8_t{3});
    REQUIRE(parsed.table.freq == descriptor.table.freq);
    REQUIRE(parsed.table.cum == descriptor.table.cum);
}

TEST(rans_descriptor_rejects_bad_magic) {
    auto bytes = valid_descriptor();
    bytes[0] ^= std::byte{0xFF};
    expect_descriptor_invalid(bytes);
}

TEST(rans_descriptor_rejects_bad_version) {
    auto bytes = valid_descriptor();
    bytes[kVersionOffset] = std::byte{2};
    expect_descriptor_invalid(bytes);
}

TEST(rans_descriptor_rejects_bad_lanes) {
    auto bytes = valid_descriptor();
    bytes[kLanesOffset] = std::byte{0};
    expect_descriptor_invalid(bytes);
    bytes[kLanesOffset] = std::byte{33};
    expect_descriptor_invalid(bytes);
}

TEST(rans_descriptor_rejects_bad_scale_bits) {
    auto bytes = valid_descriptor();
    bytes[kScaleBitsOffset] = std::byte{11};
    expect_descriptor_invalid(bytes);
}

TEST(rans_descriptor_rejects_flags) {
    auto bytes = valid_descriptor();
    bytes[kFlagsOffset] = std::byte{0x01};  // sparse format B is reserved in v1
    expect_descriptor_invalid(bytes);
    bytes[kFlagsOffset] = std::byte{0x80};
    expect_descriptor_invalid(bytes);
}

TEST(rans_descriptor_rejects_reserved) {
    auto bytes = valid_descriptor();
    bytes[kReservedOffset] = std::byte{1};
    expect_descriptor_invalid(bytes);
}

TEST(rans_descriptor_rejects_bad_frequency_sum) {
    auto bytes = valid_descriptor();
    bytes[kFreqOffset] = std::byte{0x11};  // first frequency 16 -> 17
    expect_descriptor_invalid(bytes);
}

TEST(rans_descriptor_rejects_truncated) {
    const auto bytes = valid_descriptor();
    Descriptor parsed;
    std::size_t consumed = 0;
    REQUIRE_EQ(read_descriptor(std::span<const std::byte>(bytes.data(), kDescriptorSize - 1),
                               parsed, consumed),
               Status::kTruncated);
}

TEST(rans_descriptor_rejects_unwritable_table) {
    FrequencyTable table = rans_test::uniform_table();
    table.freq[0] = 15;  // sum drops to 4095
    std::vector<std::byte> bytes;
    REQUIRE_EQ(write_descriptor(Descriptor{8, table}, bytes), Status::kInvalid);

    table = rans_test::uniform_table();
    table.cum[0] = 1;  // prefix sums no longer match the frequencies
    REQUIRE_EQ(write_descriptor(Descriptor{8, table}, bytes), Status::kInvalid);
}

TEST(rans_frame_roundtrip) {
    std::uint32_t state = 0;
    const auto bytes = valid_frame(state);
    FrameView frame;
    std::size_t consumed = 0;
    REQUIRE_EQ(read_frame(bytes, 1, frame, consumed), Status::kOk);
    REQUIRE_EQ(consumed, bytes.size());
    REQUIRE_EQ(frame.raw_size, std::uint32_t{6});
    REQUIRE_EQ(frame.state.size(), std::size_t{1});
    REQUIRE_EQ(frame.state[0], state);
    REQUIRE_EQ(frame.lane_len.size(), std::size_t{1});
    REQUIRE_EQ(frame.lane_len[0], std::uint32_t{1});
    REQUIRE_EQ(frame.payload.size(), std::size_t{1});
}

TEST(rans_frame_rejects_zero_raw_size) {
    std::uint32_t state = 0;
    auto bytes = valid_frame(state);
    bytes[0] = std::byte{0};
    bytes[1] = std::byte{0};
    bytes[2] = std::byte{0};
    bytes[3] = std::byte{0};

    FrameView frame;
    std::size_t consumed = 0;
    REQUIRE_EQ(read_frame(bytes, 1, frame, consumed), Status::kInvalid);

    EncoderOutput encoded;
    REQUIRE_EQ(encode(rans_test::bytes_of("banana"), v2_table(), kDefaultParams, 1, encoded),
               Status::kOk);
    std::vector<std::byte> out;
    REQUIRE_EQ(write_frame(encoded, 0, out), Status::kInvalid);
}

TEST(rans_frame_rejects_lane_len_mismatch) {
    std::uint32_t state = 0;
    auto bytes = valid_frame(state);
    bytes[4 + 4] = std::byte{2};  // lane_len[0]: payload has one byte

    FrameView frame;
    std::size_t consumed = 0;
    REQUIRE_EQ(read_frame(bytes, 1, frame, consumed), Status::kInvalid);
}

TEST(rans_frame_rejects_truncated_header) {
    const std::vector<std::byte> bytes(11, std::byte{0});  // one lane needs a 12-byte header
    FrameView frame;
    std::size_t consumed = 0;
    REQUIRE_EQ(read_frame(bytes, 1, frame, consumed), Status::kTruncated);
}

TEST(rans_frame_rejects_bad_lanes) {
    std::uint32_t state = 0;
    const auto bytes = valid_frame(state);
    FrameView frame;
    std::size_t consumed = 0;
    REQUIRE_EQ(read_frame(bytes, 0, frame, consumed), Status::kInvalid);
    REQUIRE_EQ(read_frame(bytes, 33, frame, consumed), Status::kInvalid);

    std::vector<std::byte> out;
    REQUIRE_EQ(write_frame(EncoderOutput{}, 1, out), Status::kInvalid);
}

TEST(rans_encode_rejects_unknown_symbol) {
    const auto table = rans_test::table_of({{'a', 4096}});
    EncoderOutput encoded;
    REQUIRE_EQ(encode(rans_test::bytes_of("ab"), table, kDefaultParams, 1, encoded),
               Status::kInvalid);
}

TEST(rans_encode_rejects_bad_lanes) {
    const auto table = rans_test::uniform_table();
    EncoderOutput encoded;
    REQUIRE_EQ(encode(rans_test::bytes_of("abc"), table, kDefaultParams, 0, encoded),
               Status::kInvalid);
    REQUIRE_EQ(encode(rans_test::bytes_of("abc"), table, kDefaultParams, 33, encoded),
               Status::kInvalid);
}

TEST(rans_encode_rejects_bad_table) {
    auto table = rans_test::uniform_table();
    table.freq[0] = 15;
    EncoderOutput encoded;
    REQUIRE_EQ(encode(rans_test::bytes_of("abc"), table, kDefaultParams, 1, encoded),
               Status::kInvalid);
}

TEST(rans_encode_rejects_bad_params) {
    const auto table = rans_test::uniform_table(8);
    EncoderOutput encoded;
    const CoderParams params{3, 8, 100};  // L is not a multiple of M
    REQUIRE_EQ(encode(rans_test::bytes_of("abc"), table, params, 1, encoded), Status::kInvalid);
}

TEST(rans_decode_rejects_truncated_payload) {
    EncoderOutput encoded;
    REQUIRE_EQ(encode(rans_test::bytes_of("banana"), v2_table(), kDefaultParams, 1, encoded),
               Status::kOk);
    const auto lut = rans_test::lut_of(v2_table(), kScale);

    const std::vector<std::uint32_t> lane_len{0};
    std::vector<std::byte> out;
    REQUIRE_EQ(decode(encoded.state, lane_len, {}, 6, 6, lut, kDefaultParams, 1, out),
               Status::kTruncated);
}

TEST(rans_decode_rejects_truncated_payload_unrolled_lanes) {
    // lanes == kDefaultLanes takes the fully unrolled decode_lanes<8> path;
    // the truncated test above only exercises the generic one-lane loop. Drop
    // the last payload byte of the last non-empty lane: the decoder must ask
    // for it back inside a decode group and report kTruncated.
    // Only symbols of v2_table: 'banana' six times.
    const std::vector<std::byte> symbols =
        rans_test::bytes_of("bananabananabananabananabananabanana");
    EncoderOutput encoded;
    REQUIRE_EQ(encode(symbols, v2_table(), kDefaultParams, 8, encoded), Status::kOk);
    const auto lut = rans_test::lut_of(v2_table(), kScale);

    std::vector<std::uint32_t> lane_len = rans_test::lane_lengths(encoded);
    std::vector<std::byte> payload = rans_test::concat_regions(encoded);
    REQUIRE(!payload.empty());
    payload.pop_back();
    std::size_t victim = lane_len.size();
    while (victim > 0 && lane_len[victim - 1] == 0) {
        --victim;
    }
    REQUIRE(victim > 0);
    --lane_len[victim - 1];

    std::vector<std::byte> out;
    REQUIRE_EQ(decode(encoded.state, lane_len, payload, static_cast<std::uint32_t>(symbols.size()),
                      symbols.size(), lut, kDefaultParams, 8, out),
               Status::kTruncated);
}

TEST(rans_decode_rejects_corrupt_state) {
    const auto table = rans_test::table_of({{'a', 4096}});
    EncoderOutput encoded;
    REQUIRE_EQ(encode(rans_test::bytes_of("aaaa"), table, kDefaultParams, 1, encoded), Status::kOk);
    REQUIRE_EQ(encoded.state[0], kLowerBound);

    const auto lut = rans_test::lut_of(table, kScale);
    std::vector<std::uint32_t> state{encoded.state[0] + kScale};
    const std::vector<std::uint32_t> lane_len{0};
    std::vector<std::byte> out;
    REQUIRE_EQ(decode(state, lane_len, {}, 4, 4, lut, kDefaultParams, 1, out), Status::kCorrupt);
}

TEST(rans_decode_rejects_trailing_bytes) {
    const auto table = rans_test::table_of({{'a', 4096}});
    const auto lut = rans_test::lut_of(table, kScale);
    const std::vector<std::uint32_t> state{kLowerBound};
    const std::vector<std::uint32_t> lane_len{1};
    const std::vector<std::byte> payload{std::byte{0}};
    std::vector<std::byte> out;
    REQUIRE_EQ(decode(state, lane_len, payload, 4, 4, lut, kDefaultParams, 1, out),
               Status::kCorrupt);
}

TEST(rans_decode_rejects_bad_arguments) {
    const auto table = rans_test::uniform_table();
    const auto lut = rans_test::lut_of(table, kScale);
    const std::vector<std::uint32_t> state{kLowerBound};
    const std::vector<std::uint32_t> lane_len{0};
    std::vector<std::byte> out;

    REQUIRE_EQ(decode(state, lane_len, {}, 1, 1, lut, kDefaultParams, 0, out), Status::kInvalid);
    REQUIRE_EQ(decode(state, lane_len, {}, 1, 1, lut, kDefaultParams, 33, out), Status::kInvalid);
    REQUIRE_EQ(decode(state, lane_len, {}, 0, 1, lut, kDefaultParams, 1, out), Status::kInvalid);
    // State vector does not match the lane count.
    REQUIRE_EQ(decode(state, lane_len, {}, 1, 1, lut, kDefaultParams, 2, out), Status::kInvalid);
    // Lane lengths do not add up to the payload size.
    const std::vector<std::uint32_t> one_lane_len{1};
    REQUIRE_EQ(decode(state, one_lane_len, {}, 1, 1, lut, kDefaultParams, 1, out),
               Status::kInvalid);
    // The LUT does not match the scale.
    const digamma::codec::rans::DecodeTable empty_lut;
    REQUIRE_EQ(decode(state, lane_len, {}, 1, 1, empty_lut, kDefaultParams, 1, out),
               Status::kInvalid);
}

TEST(rans_decode_rejects_raw_size_over_limit) {
    const auto table = rans_test::table_of({{'a', 4096}});
    const auto lut = rans_test::lut_of(table, kScale);
    const std::vector<std::uint32_t> state{kLowerBound};
    const std::vector<std::uint32_t> lane_len{0};
    std::vector<std::byte> out;

    // A degenerate table decodes symbols without consuming any payload; the
    // budget must reject a hostile raw_size before allocating or looping.
    REQUIRE_EQ(decode(state, lane_len, {}, std::uint32_t{1} << 30, std::size_t{1} << 20, lut,
                      kDefaultParams, 1, out),
               Status::kInvalid);
    REQUIRE(out.empty());

    // Exactly the budget is accepted.
    REQUIRE_EQ(decode(state, lane_len, {}, std::uint32_t{1} << 20, std::size_t{1} << 20, lut,
                      kDefaultParams, 1, out),
               Status::kOk);
    REQUIRE_EQ(out.size(), std::size_t{1} << 20);
}

TEST(rans_decode_rejects_bad_initial_state) {
    const auto table = rans_test::table_of({{'a', 4096}});
    const auto lut = rans_test::lut_of(table, kScale);
    const std::vector<std::uint32_t> lane_len{0};
    std::vector<std::byte> out;
    for (const std::uint32_t initial : {std::uint32_t{0}, kLowerBound * 256}) {
        const std::vector<std::uint32_t> state{initial};
        REQUIRE_EQ(decode(state, lane_len, {}, 4, 4, lut, kDefaultParams, 1, out),
                   Status::kInvalid);
    }
}
