// DGLZ negative tests: every malformed payload must produce a status, never a
// crash, an unbounded allocation or a partially decoded block.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <vector>

#include "dglz_test_support.hpp"
#include "digamma/codec/dglz/dglz.hpp"
#include "digamma/codec/detail/dglz/token_block.hpp"

// --- failing allocator -------------------------------------------------------
// Replaces the global allocation functions for this test executable so the
// kOutOfMemory paths can be exercised deterministically.
//
// Only allocations of at least g_fail_threshold bytes fail. The MSVC debug STL
// allocates a container proxy inside the noexcept default constructor of
// std::vector, so failing *every* allocation would std::terminate before the
// codec is even entered; a threshold well above those bookkeeping blocks lets
// the codec's real buffers fail instead. The threshold is only lowered around
// the call under test.

namespace {
constexpr std::size_t kNeverFail = static_cast<std::size_t>(-1);
std::size_t g_fail_threshold = kNeverFail;

// Fails every allocation of at least `threshold` bytes while it lives and
// restores the previous threshold on destruction (also when a REQUIRE throws).
class FailWindow {
public:
    explicit FailWindow(std::size_t threshold) noexcept : previous_(g_fail_threshold) {
        g_fail_threshold = threshold;
    }
    ~FailWindow() {
        g_fail_threshold = previous_;
    }
    FailWindow(const FailWindow&) = delete;
    FailWindow& operator=(const FailWindow&) = delete;

private:
    std::size_t previous_;
};
}  // namespace

void* operator new(std::size_t size) {
    if (size >= g_fail_threshold) {
        throw std::bad_alloc();
    }
    void* pointer = std::malloc(size == 0 ? 1 : size);
    if (pointer == nullptr) {
        throw std::bad_alloc();
    }
    return pointer;
}

void* operator new[](std::size_t size) {
    return ::operator new(size);
}

void operator delete(void* pointer) noexcept {
    std::free(pointer);
}

void operator delete[](void* pointer) noexcept {
    std::free(pointer);
}

void operator delete(void* pointer, std::size_t) noexcept {
    std::free(pointer);
}

void operator delete[](void* pointer, std::size_t) noexcept {
    std::free(pointer);
}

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

// Last non-empty frame of a payload, located through the directory.
struct FrameSlot {
    std::size_t entry = 0;
    std::size_t offset = 0;
    std::uint32_t size = 0;
};

FrameSlot last_frame(const std::vector<std::byte>& payload, const Layout& layout) {
    FrameSlot slot;
    std::size_t offset = layout.frames_offset;
    for (std::size_t entry = 0; entry < layout.entry_count; ++entry) {
        const std::uint32_t comp = load_u32(payload, layout.directory_offset + entry * 8 + 4);
        if (comp != 0) {
            slot = {entry, offset, comp};
        }
        offset += comp;
    }
    REQUIRE_EQ(offset, payload.size());
    return slot;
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

TEST(error_cumulative_raw_budget) {
    // Two segments of the same stream: each raw_size is within N on its own,
    // the sum is not.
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
    // per-stream bound, but all six together exceed the global 3N budget.
    const std::vector<std::byte> data(64 * 1024 + 10, std::byte{0x61});
    std::vector<std::byte> payload = compress_ok(data, Config{});
    const Layout layout = layout_of(payload);
    REQUIRE_EQ(layout.stream_mask, std::uint8_t{0x3F});
    for (std::size_t stream = 0; stream < 6; ++stream) {
        const std::size_t entry = layout.directory_offset + stream * 2 * 8;
        REQUIRE(load_u32(payload, entry) != 0u);
        store_u32(payload, entry, static_cast<std::uint32_t>(data.size()));
        store_u32(payload, entry + 4, 68);
    }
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
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kTruncated);
}

TEST(error_lanes_mismatch) {
    // The payload was written for 8 lanes; parsing it as 4 must fail.
    const std::vector<std::byte> data = sample();
    const std::vector<std::byte> payload = compress_ok(data, Config{});
    Config config;
    config.lanes = 4;
    REQUIRE(decompress(payload, static_cast<std::uint32_t>(data.size()), config).status != Status::kOk);
}

TEST(error_hostile_state) {
    const std::vector<std::byte> one{std::byte{0x5A}};
    for (const std::uint32_t hostile : {0u, 0xFFFFFFFFu}) {
        std::vector<std::byte> payload = compress_ok(one, Config{});
        const Layout layout = layout_of(payload);
        const FrameSlot slot = last_frame(payload, layout);
        REQUIRE(slot.size >= 4 + 8 * 8);

        store_u32(payload, slot.offset + 4, hostile);         // state[0]
        store_u32(payload, slot.offset + 4 + 8 * 4, 1);       // lane_len[0]
        store_u32(payload, layout.directory_offset + slot.entry * 8 + 4, slot.size + 1);
        payload.push_back(std::byte{0});  // the one lane byte

        const Status status = decode_status(payload, 1);
        REQUIRE(status != Status::kOk);
        REQUIRE((status == Status::kInvalid || status == Status::kTruncated || status == Status::kCorrupt));
    }
}

TEST(error_max_block_size) {
    const std::vector<std::byte> data = sample();
    Config config;
    config.max_block_size = 1000;
    REQUIRE_EQ(digamma::codec::dglz::compress(data, config).status, Status::kInvalid);

    const std::vector<std::byte> payload = compress_ok(data, Config{});
    REQUIRE_EQ(decompress(payload, static_cast<std::uint32_t>(data.size()), config).status, Status::kInvalid);
    config.max_block_size = 0;
    REQUIRE_EQ(decompress(payload, static_cast<std::uint32_t>(data.size()), config).status, Status::kInvalid);
}

TEST(error_max_window) {
    const std::vector<std::byte> data = sample();
    const std::vector<std::byte> payload = compress_ok(data, Config{});
    Config config;
    config.max_window = 0;
    REQUIRE_EQ(decompress(payload, static_cast<std::uint32_t>(data.size()), config).status, Status::kInvalid);
    config.max_window = digamma::codec::lz::kMaxWindow + 1;
    REQUIRE_EQ(decompress(payload, static_cast<std::uint32_t>(data.size()), config).status, Status::kInvalid);
}

TEST(into_paths_are_direct_and_checked) {
    using digamma::codec::dglz::compress_into;
    using digamma::codec::dglz::decompress_into;

    const std::vector<std::byte> data = sample();
    const std::uint32_t expected = static_cast<std::uint32_t>(data.size());

    // Too-small output: written carries the required size.
    std::size_t written = 0;
    std::vector<std::byte> tiny(8);
    REQUIRE_EQ(compress_into(data, tiny, written, Config{}), Status::kInvalid);
    REQUIRE(written > tiny.size());

    std::vector<std::byte> payload(written);
    REQUIRE_EQ(compress_into(data, payload, written, Config{}), Status::kOk);
    payload.resize(written);

    // Wrong output size for decompress_into.
    std::vector<std::byte> wrong(expected + 1);
    REQUIRE_EQ(decompress_into(payload, wrong, Config{}), Status::kInvalid);

    std::vector<std::byte> restored(expected);
    REQUIRE_EQ(decompress_into(payload, restored, Config{}), Status::kOk);
    REQUIRE(restored == data);

    // Damaged payload: the last byte belongs to the last frame.
    payload.pop_back();
    REQUIRE_EQ(decompress_into(payload, restored, Config{}), Status::kTruncated);
}

TEST(out_of_memory_is_reported) {
    const std::vector<std::byte> data = sample();
    const std::vector<std::byte> payload = sample_payload();
    const std::uint32_t size = static_cast<std::uint32_t>(data.size());

    Status compress_status = Status::kOk;
    Status decompress_status = Status::kOk;
    {
        // 4 KiB: above the STL proxy/small-object blocks, below the codec buffers.
        const FailWindow window(4096);
        compress_status = digamma::codec::dglz::compress(data, Config{}).status;
        decompress_status = decompress(payload, size, Config{}).status;
    }

    REQUIRE_EQ(compress_status, Status::kOutOfMemory);
    REQUIRE_EQ(decompress_status, Status::kOutOfMemory);
}
