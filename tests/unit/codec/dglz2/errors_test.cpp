// DGLZ2 negative tests: every malformed payload must produce a status, never a
// crash, an unbounded allocation or a partially decoded block.

#include <cstddef>
#include <cstdint>
#include <vector>

#include "dglz2_test_support.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"

namespace {

using dglz2_test::compress_ok;
using dglz2_test::Config;
using dglz2_test::decompress;
using dglz2_test::layout_of;
using dglz2_test::Layout;
using dglz2_test::load_u16;
using dglz2_test::load_u32;
using dglz2_test::params_of;
using dglz2_test::Status;
using dglz2_test::store_u32;
using dglz2_test::text_bytes;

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
    return decompress(payload, expected, params_of(Config{})).status;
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
    const std::uint16_t patched = static_cast<std::uint16_t>(frequency + 1);
    payload[layout.tables_offset] = static_cast<std::byte>(patched & 0xFFu);
    payload[layout.tables_offset + 1] = static_cast<std::byte>((patched >> 8) & 0xFFu);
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

TEST(error_cumulative_raw_budget) {
    // Two segments of one stream: each raw_size is within N on its own, the
    // sum is not.
    const std::vector<std::byte> data(64 * 1024 + 10, std::byte{0x61});
    std::vector<std::byte> payload = compress_ok(data, Config{});
    const Layout layout = layout_of(payload);
    REQUIRE_EQ(layout.num_segments, 2u);

    const std::size_t entry = layout.directory_offset;  // LIT segment 0
    const std::uint32_t comp = load_u32(payload, entry + 4);
    REQUIRE(comp != 0);
    REQUIRE_EQ(load_u32(payload, entry + 8), 0u);  // LIT segment 1 is empty
    store_u32(payload, entry + 8, static_cast<std::uint32_t>(data.size()));
    store_u32(payload, entry + 12, comp);
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kInvalid);
}

TEST(error_global_raw_budget) {
    // Every stream's first segment claims N symbols: each stream is within the
    // per-stream bound, but together they exceed the global 4N budget.
    const std::vector<std::byte> data = text_bytes(64 * 1024 + 10);
    std::vector<std::byte> payload = compress_ok(data, Config{});
    const Layout layout = layout_of(payload);
    REQUIRE_EQ(layout.num_segments, 2u);
    std::size_t streams = 0;
    for (std::size_t stream = 0; stream < 8; ++stream) {
        if ((layout.stream_mask & (1u << stream)) == 0) {
            continue;
        }
        const std::size_t entry = layout.directory_offset + stream * 2 * 8;
        // Each stream must be exactly N: first segment N symbols, second empty.
        store_u32(payload, entry, static_cast<std::uint32_t>(data.size()));
        store_u32(payload, entry + 4, 68);
        store_u32(payload, entry + 8, 0);
        store_u32(payload, entry + 12, 0);
        ++streams;
    }
    REQUIRE(streams >= 5);
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kInvalid);
}

TEST(error_flagged_stream_without_symbols) {
    const std::vector<std::byte> one{std::byte{0x5A}};
    std::vector<std::byte> payload = compress_ok(one, Config{});
    const Layout layout = layout_of(payload);
    REQUIRE_EQ(layout.stream_mask, std::uint8_t{0x03});  // LIT and LL
    store_u32(payload, layout.directory_offset, 0);       // LIT raw_size
    store_u32(payload, layout.directory_offset + 4, 0);   // LIT comp_size
    REQUIRE_EQ(decode_status(payload, 1), Status::kInvalid);
}

TEST(error_empty_stream_mask) {
    // A mask with no streams leaves the LZ layer nothing to reconstruct from.
    const std::vector<std::byte> data = sample();
    std::vector<std::byte> payload = sample_payload();
    payload.resize(16);
    payload[9] = std::byte{0};
    // The entropy layer is fine (nothing to decode); the reconstruction then
    // reports corrupt streams, not a truncated payload.
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kCorrupt);
}

TEST(error_trailing_bytes) {
    const std::vector<std::byte> data = sample();
    std::vector<std::byte> payload = sample_payload();
    payload.push_back(std::byte{0});
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kCorrupt);
}

TEST(error_bad_payload_header) {
    const std::vector<std::byte> data = sample();
    std::vector<std::byte> payload = sample_payload();
    payload[0] = std::byte{1};  // version
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kInvalid);

    payload = sample_payload();
    payload[1] = static_cast<std::byte>(std::to_integer<std::uint8_t>(payload[1]) | 0x10u);  // unknown flag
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

TEST(error_slot_stream_is_reserved) {
    const std::vector<std::byte> data = sample();
    std::vector<std::byte> payload = sample_payload();
    payload[9] = static_cast<std::byte>(std::to_integer<std::uint8_t>(payload[9]) | 0x80u);
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kUnsupported);

    auto params = params_of(Config{});
    params.dist_mode = 1;
    const std::vector<std::byte> original = sample_payload();
    REQUIRE_EQ(decompress(original, static_cast<std::uint32_t>(data.size()), params).status, Status::kUnsupported);
}

TEST(error_rep_stream_without_header_flag) {
    const std::vector<std::byte> data = sample();
    Config config;
    config.rep = false;
    std::vector<std::byte> payload = compress_ok(data, config);
    payload[9] = static_cast<std::byte>(std::to_integer<std::uint8_t>(payload[9]) | 0x40u);
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kInvalid);
}

TEST(error_rep_header_flag_without_params) {
    const std::vector<std::byte> data = sample();
    Config config;
    config.adaptive = false;
    const std::vector<std::byte> payload = compress_ok(data, config);
    auto params = params_of(Config{});
    params.flags = static_cast<std::uint8_t>(params.flags & ~0x02u);  // clear REP
    params.rep_count = 0;
    REQUIRE_EQ(decompress(payload, static_cast<std::uint32_t>(data.size()), params).status, Status::kInvalid);
}

TEST(error_lanes_mismatch) {
    const std::vector<std::byte> data = sample();
    const std::vector<std::byte> payload = sample_payload();
    auto params = params_of(Config{});
    params.lanes = 4;  // the payload was written for 8
    REQUIRE(decompress(payload, static_cast<std::uint32_t>(data.size()), params).status != Status::kOk);
}

TEST(error_hostile_state) {
    const std::vector<std::byte> one{std::byte{0x5A}};
    for (const std::uint32_t hostile : {0u, 0xFFFFFFFFu}) {
        std::vector<std::byte> payload = compress_ok(one, Config{});
        const Layout layout = layout_of(payload);
        // Last non-empty frame: locate it through the directory.
        std::size_t offset = layout.frames_offset;
        std::size_t last_offset = 0;
        std::uint32_t last_size = 0;
        for (std::size_t entry = 0; entry < layout.entry_count; ++entry) {
            const std::uint32_t comp = load_u32(payload, layout.directory_offset + entry * 8 + 4);
            if (comp != 0) {
                last_offset = offset;
                last_size = comp;
            }
            offset += comp;
        }
        REQUIRE(last_size >= 4 + 8 * 8);
        store_u32(payload, last_offset + 4, hostile);  // state[0]

        const Status status = decode_status(payload, 1);
        REQUIRE(status != Status::kOk);
        REQUIRE((status == Status::kInvalid || status == Status::kTruncated || status == Status::kCorrupt));
    }
}

TEST(error_params_window_out_of_range) {
    const std::vector<std::byte> data = sample();
    const std::vector<std::byte> payload = sample_payload();
    auto params = params_of(Config{});
    params.window = digamma::codec::lz::kMaxWindow + 1;
    REQUIRE_EQ(decompress(payload, static_cast<std::uint32_t>(data.size()), params).status, Status::kInvalid);
}

TEST(error_num_segments_mismatch) {
    const std::vector<std::byte> data = sample();
    std::vector<std::byte> payload = sample_payload();
    store_u32(payload, 12, load_u32(payload, 12) + 1);
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kInvalid);
}

TEST(error_reserved_header_fields) {
    const std::vector<std::byte> data = sample();
    std::vector<std::byte> payload = sample_payload();
    payload[2] = std::byte{1};  // reserved
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kInvalid);

    payload = sample_payload();
    payload[10] = std::byte{1};  // reserved2
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kInvalid);
}

TEST(error_lane_len_mismatch) {
    const std::vector<std::byte> data = sample();
    std::vector<std::byte> payload = sample_payload();
    const Layout layout = layout_of(payload);
    const std::size_t entry = first_frame_entry(payload, layout);
    REQUIRE(entry < layout.entry_count);
    std::size_t frame_offset = layout.frames_offset;
    for (std::size_t index = 0; index < entry; ++index) {
        frame_offset += load_u32(payload, layout.directory_offset + index * 8 + 4);
    }
    const std::size_t lane_len_offset = frame_offset + 4 + 4 * 8;  // after raw_size and state[8]
    store_u32(payload, lane_len_offset, load_u32(payload, lane_len_offset) + 1);
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kInvalid);
}
