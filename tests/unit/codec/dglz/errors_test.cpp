// DGLZ negative tests: every malformed payload must produce a status, never a
// crash, an unbounded allocation or a partially decoded block.

#include <cstddef>
#include <cstdint>
#include <vector>

#include "dglz_test_support.hpp"
#include "digamma/codec/dglz/dglz.hpp"

namespace {

using dglz_test::compress_ok;
using dglz_test::Config;
using dglz_test::decompress;
using dglz_test::layout_of;
using dglz_test::Layout;
using dglz_test::load_u16;
using dglz_test::load_u32;
using dglz_test::store_u16;
using dglz_test::store_u32;
using dglz_test::text_bytes;
using digamma::codec::dglz::Status;

std::vector<std::byte> sample() {
    return text_bytes(5000);
}

std::vector<std::byte> sample_payload() {
    return compress_ok(sample(), Config{});
}

// Index of the first directory record with a non-empty frame.
std::size_t first_frame_entry(const std::vector<std::byte>& payload, const Layout& layout) {
    for (std::size_t entry = 0; entry < layout.entry_count; ++entry) {
        if (load_u32(payload, layout.directory_offset + entry * 8) != 0) {
            return entry;
        }
    }
    return layout.entry_count;
}

Status decode_status(const std::vector<std::byte>& payload, std::uint32_t expected) {
    return decompress(payload, expected, Config{}).status;
}

}  // namespace

TEST(error_empty_payload) {
    REQUIRE_EQ(decode_status({}, 100), Status::kInvalid);
}

TEST(error_truncated_payload) {
    const std::vector<std::byte> data = sample();
    std::vector<std::byte> payload = sample_payload();
    payload.pop_back();
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kTruncated);
}

TEST(error_truncated_table) {
    const std::vector<std::byte> data = sample();
    std::vector<std::byte> payload = sample_payload();
    payload.resize(16 + 100);
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kTruncated);
}

TEST(error_truncated_directory) {
    const std::vector<std::byte> data = sample();
    std::vector<std::byte> payload = sample_payload();
    const Layout layout = layout_of(payload);
    payload.resize(layout.directory_offset + 3);
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kTruncated);
}

TEST(error_truncated_frames) {
    const std::vector<std::byte> data = sample();
    std::vector<std::byte> payload = sample_payload();
    const Layout layout = layout_of(payload);
    payload.resize(layout.frames_offset);
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kTruncated);
}

TEST(error_frequency_sum) {
    const std::vector<std::byte> data = sample();
    std::vector<std::byte> payload = sample_payload();
    const Layout layout = layout_of(payload);
    const std::uint16_t frequency = load_u16(payload, layout.tables_offset);
    store_u16(payload, layout.tables_offset, static_cast<std::uint16_t>(frequency + 1));
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kInvalid);
}

TEST(error_comp_size_out_of_bounds) {
    const std::vector<std::byte> data = sample();
    std::vector<std::byte> payload = sample_payload();
    const Layout layout = layout_of(payload);
    const std::size_t entry = first_frame_entry(payload, layout);
    REQUIRE(entry < layout.entry_count);
    store_u32(payload, layout.directory_offset + entry * 8 + 4, 0xFFFFFFF0u);
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kTruncated);
}

TEST(error_comp_size_below_frame_header) {
    const std::vector<std::byte> data = sample();
    std::vector<std::byte> payload = sample_payload();
    const Layout layout = layout_of(payload);
    const std::size_t entry = first_frame_entry(payload, layout);
    REQUIRE(entry < layout.entry_count);
    store_u32(payload, layout.directory_offset + entry * 8 + 4, 7);
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kInvalid);
}

TEST(error_raw_size_larger_than_expected) {
    const std::vector<std::byte> data = sample();
    const std::uint32_t expected = static_cast<std::uint32_t>(data.size());
    std::vector<std::byte> payload = sample_payload();
    const Layout layout = layout_of(payload);
    const std::size_t entry = first_frame_entry(payload, layout);
    REQUIRE(entry < layout.entry_count);
    store_u32(payload, layout.directory_offset + entry * 8, expected + 1);
    REQUIRE_EQ(decode_status(payload, expected), Status::kInvalid);
}

TEST(error_raw_size_disagrees_with_frame) {
    const std::vector<std::byte> data = sample();
    std::vector<std::byte> payload = sample_payload();
    const Layout layout = layout_of(payload);
    const std::size_t entry = first_frame_entry(payload, layout);
    REQUIRE(entry < layout.entry_count);
    const std::uint32_t raw = load_u32(payload, layout.directory_offset + entry * 8);
    REQUIRE(raw < data.size());
    store_u32(payload, layout.directory_offset + entry * 8, raw + 1);
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kCorrupt);
}

TEST(error_empty_entry_with_frame) {
    // "a" repeated past one segment: the second segment starts no token, so
    // every stream's segment-1 record is {0, 0}. A frame size on it is invalid.
    const std::vector<std::byte> data(64 * 1024 + 10, std::byte{0x61});
    std::vector<std::byte> payload = compress_ok(data, Config{});
    const Layout layout = layout_of(payload);
    REQUIRE_EQ(layout.num_segments, 2u);
    const std::size_t last = layout.entry_count - 1;
    REQUIRE_EQ(load_u32(payload, layout.directory_offset + last * 8), 0u);
    REQUIRE_EQ(load_u32(payload, layout.directory_offset + last * 8 + 4), 0u);
    store_u32(payload, layout.directory_offset + last * 8 + 4, 4);
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kInvalid);
}

TEST(error_trailing_bytes) {
    const std::vector<std::byte> data = sample();
    std::vector<std::byte> payload = sample_payload();
    payload.push_back(std::byte{0});
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kCorrupt);
}

TEST(error_expected_size_mismatch) {
    const std::vector<std::byte> data = sample();
    const std::vector<std::byte> payload = sample_payload();
    const std::uint32_t expected = static_cast<std::uint32_t>(data.size());
    REQUIRE_EQ(decode_status(payload, expected + 1), Status::kInvalid);
    REQUIRE_EQ(decode_status(payload, expected - 1), Status::kInvalid);
    REQUIRE_EQ(decode_status(payload, 0), Status::kInvalid);
}

TEST(error_bad_lz_header) {
    const std::vector<std::byte> data = sample();
    std::vector<std::byte> payload = sample_payload();
    payload[0] = std::byte{2};  // version
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kInvalid);

    payload = sample_payload();
    payload[8] = std::byte{8};  // segment_shift
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kInvalid);
}

TEST(error_table_per_segment_is_unsupported) {
    const std::vector<std::byte> data = sample();
    std::vector<std::byte> payload = sample_payload();
    payload[1] = static_cast<std::byte>(std::to_integer<std::uint8_t>(payload[1]) | 0x02u);
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kUnsupported);
}

TEST(error_lanes_out_of_range) {
    const std::vector<std::byte> data = sample();
    const std::vector<std::byte> payload = sample_payload();
    Config config;
    config.lanes = 0;
    REQUIRE_EQ(decompress(payload, static_cast<std::uint32_t>(data.size()), config).status, Status::kInvalid);
    config.lanes = 33;
    REQUIRE_EQ(decompress(payload, static_cast<std::uint32_t>(data.size()), config).status, Status::kInvalid);
}

TEST(registry_store_roundtrip) {
    const std::vector<std::byte> data = text_bytes(1000);
    const auto compressed = digamma::codec::dglz::compress_with(0, data, Config{});
    REQUIRE_EQ(compressed.status, Status::kOk);
    REQUIRE(compressed.bytes == data);

    const auto decompressed = digamma::codec::dglz::decompress_with(
        0, compressed.bytes, static_cast<std::uint32_t>(data.size()), Config{});
    REQUIRE_EQ(decompressed.status, Status::kOk);
    REQUIRE(decompressed.bytes == data);

    REQUIRE_EQ(digamma::codec::dglz::decompress_with(
                   0, data, static_cast<std::uint32_t>(data.size()) + 1, Config{}).status,
               Status::kInvalid);
}

TEST(registry_unknown_codec_id) {
    const std::vector<std::byte> data = sample();
    REQUIRE_EQ(digamma::codec::dglz::compress_with(0x11, data, Config{}).status, Status::kUnsupported);
    REQUIRE_EQ(digamma::codec::dglz::decompress_with(0x11, data, static_cast<std::uint32_t>(data.size()),
                                                    Config{}).status,
               Status::kUnsupported);
    REQUIRE_EQ(digamma::codec::dglz::decompress_with(0x01, data, static_cast<std::uint32_t>(data.size()),
                                                    Config{}).status,
               Status::kUnsupported);
}
