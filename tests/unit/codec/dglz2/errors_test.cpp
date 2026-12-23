// DGLZ2 negative tests: every malformed payload must produce a status, never a
// crash, an unbounded allocation or a partially decoded block.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <vector>

#include "dglz2_test_support.hpp"
#include "digamma/codec/dglz2/backend.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"
#include "digamma/codec/detail/dglz2/streams.hpp"

// --- failing allocator -------------------------------------------------------
// Same approach as the DGLZ errors test: replace the global allocation
// functions and fail only allocations of at least g_fail_threshold bytes. The
// MSVC debug STL allocates container proxies inside noexcept constructors, so
// failing every allocation would std::terminate before the codec is entered.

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

using dglz2_test::compress_ok;
using dglz2_test::Config;
using dglz2_test::decompress;
using dglz2_test::decompress_ok;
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

// Last non-empty frame of a payload, located through the directory.
struct FrameSlot {
    std::size_t entry = 0;
    std::size_t offset = 0;
    std::uint32_t size = 0;
};

// A parse backend that returns a token sequence violating the block bounds:
// accepting it would underflow the stream builder.
class GarbageParseBackend final : public digamma::codec::dglz2::ParseBackend {
public:
    [[nodiscard]] const char* name() const noexcept override {
        return "garbage";
    }

    [[nodiscard]] digamma::codec::dglz2::ParseOutcome parse(
        const digamma::codec::dglz2::ParseJob& /*job*/,
        std::vector<digamma::codec::dglz2::Token>& tokens) override {
        tokens.push_back(digamma::codec::dglz2::Token::match(0, 0xFFFFFFFFu, 0, -1));
        return {digamma::codec::dglz2::BackendError::kOk, Status::kOk};
    }

    [[nodiscard]] digamma::codec::dglz2::ParseMetrics take_metrics() noexcept override {
        return {};
    }
};

// A parse backend whose tokens cover the block and stay in bounds, but whose
// REP code lies about the MTF state: rep_index 0 while rep[0] is still 1, the
// distance being 2. Accepting it would make the payload decode to other bytes.
class LyingRepParseBackend final : public digamma::codec::dglz2::ParseBackend {
public:
    [[nodiscard]] const char* name() const noexcept override {
        return "lying-rep";
    }

    [[nodiscard]] digamma::codec::dglz2::ParseOutcome parse(
        const digamma::codec::dglz2::ParseJob& job,
        std::vector<digamma::codec::dglz2::Token>& tokens) override {
        const auto size = static_cast<std::uint32_t>(job.data.size());
        tokens.push_back(digamma::codec::dglz2::Token::literal(0, 10));
        tokens.push_back(digamma::codec::dglz2::Token::match(10, 100, 2, 0));  // rep[0] is 1, not 2
        tokens.push_back(digamma::codec::dglz2::Token::literal(110, size - 110));
        return {digamma::codec::dglz2::BackendError::kOk, Status::kOk};
    }

    [[nodiscard]] digamma::codec::dglz2::ParseMetrics take_metrics() noexcept override {
        return {};
    }
};

// A parse backend that appends a zero-length literal run at the block end: the
// coverage check alone would accept it, but a token at position == size would
// index past the streams.
class TailTokenParseBackend final : public digamma::codec::dglz2::ParseBackend {
public:
    [[nodiscard]] const char* name() const noexcept override {
        return "tail-token";
    }

    [[nodiscard]] digamma::codec::dglz2::ParseOutcome parse(
        const digamma::codec::dglz2::ParseJob& job,
        std::vector<digamma::codec::dglz2::Token>& tokens) override {
        const auto size = static_cast<std::uint32_t>(job.data.size());
        tokens.push_back(digamma::codec::dglz2::Token::literal(0, size));
        tokens.push_back(digamma::codec::dglz2::Token::literal(size, 0));
        return {digamma::codec::dglz2::BackendError::kOk, Status::kOk};
    }

    [[nodiscard]] digamma::codec::dglz2::ParseMetrics take_metrics() noexcept override {
        return {};
    }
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
    // Dense tables: the tables start with the raw frequencies (a sparse table
    // starts with its 32-byte bitmap, which is a different test).
    const std::vector<std::byte> data = sample();
    Config config;
    config.sparse_tables = false;
    std::vector<std::byte> payload = compress_ok(data, config);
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
    // sum is not. Segments are requested explicitly (the default is one).
    const std::vector<std::byte> data(64 * 1024 + 10, std::byte{0x61});
    Config config;
    config.segment_shift = 16;
    std::vector<std::byte> payload = compress_ok(data, config);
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
    Config config;
    config.segment_shift = 16;
    std::vector<std::byte> payload = compress_ok(data, config);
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
    payload[1] = static_cast<std::byte>(std::to_integer<std::uint8_t>(payload[1]) | 0x20u);  // unknown flag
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
        const FrameSlot slot = last_frame(payload, layout);
        REQUIRE(slot.size >= 4 + 8 * 8);

        // Hostile initial state and a lane length that still matches the frame.
        store_u32(payload, slot.offset + 4, hostile);                    // state[0]
        const std::size_t lane_len_offset = slot.offset + 4 + 4 * 8;     // after raw_size and state[8]
        store_u32(payload, lane_len_offset, load_u32(payload, lane_len_offset) + 1);
        store_u32(payload, layout.directory_offset + slot.entry * 8 + 4, slot.size + 1);
        payload.push_back(std::byte{0});  // the one extra lane byte

        const Status status = decode_status(payload, 1);
        REQUIRE(status != Status::kOk);
        REQUIRE((status == Status::kInvalid || status == Status::kTruncated || status == Status::kCorrupt));
    }
}

TEST(error_empty_entry_with_frame) {
    // An entry with raw_size 0 must not claim a frame. Two segments are
    // requested explicitly (the default is one) so an empty entry exists.
    const std::vector<std::byte> data(64 * 1024 + 10, std::byte{0x61});
    Config config;
    config.segment_shift = 16;
    std::vector<std::byte> payload = compress_ok(data, config);
    const Layout layout = layout_of(payload);
    std::size_t empty = layout.entry_count;
    for (std::size_t entry = 0; entry < layout.entry_count; ++entry) {
        if (load_u32(payload, layout.directory_offset + entry * 8) == 0 &&
            load_u32(payload, layout.directory_offset + entry * 8 + 4) == 0) {
            empty = entry;
            break;
        }
    }
    REQUIRE(empty < layout.entry_count);
    store_u32(payload, layout.directory_offset + empty * 8 + 4, 4);
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kInvalid);
}

TEST(error_lane_len_distribution_mismatch) {
    // Same sum as the frame payload, but one byte moved from lane 1 to lane 0:
    // read_frame accepts it (the sum matches) and the rANS decode must reject
    // the wrong per-lane split.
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
    const std::uint32_t lane0 = load_u32(payload, lane_len_offset);
    const std::uint32_t lane1 = load_u32(payload, lane_len_offset + 4);
    REQUIRE(lane1 > 0);
    store_u32(payload, lane_len_offset, lane0 + 1);
    store_u32(payload, lane_len_offset + 4, lane1 - 1);

    const Status status = decode_status(payload, static_cast<std::uint32_t>(data.size()));
    REQUIRE(status != Status::kOk);
    REQUIRE((status == Status::kInvalid || status == Status::kTruncated || status == Status::kCorrupt));
}

TEST(into_paths_are_direct_and_checked) {
    using digamma::codec::dglz2::compress_into;
    using digamma::codec::dglz2::decompress_into;

    const std::vector<std::byte> data = sample();
    const std::uint32_t expected = static_cast<std::uint32_t>(data.size());
    const auto params = params_of(Config{});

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
    REQUIRE_EQ(decompress_into(payload, wrong, params), Status::kInvalid);

    std::vector<std::byte> restored(expected);
    REQUIRE_EQ(decompress_into(payload, restored, params), Status::kOk);
    REQUIRE(restored == data);

    // Damaged payload.
    payload.pop_back();
    REQUIRE_EQ(decompress_into(payload, restored, params), Status::kTruncated);
}

TEST(error_parse_backend_tokens_are_validated) {
    // A backend token sequence that is out of bounds is not trusted: the codec
    // falls back to the CPU parser and the payload still round-trips.
    const std::vector<std::byte> data = text_bytes(1000);
    GarbageParseBackend backend;
    const auto result = digamma::codec::dglz2::compress(data, Config{}, nullptr, &backend);
    REQUIRE_EQ(result.status, Status::kOk);
    const std::vector<std::byte> decoded =
        decompress_ok(result.bytes, static_cast<std::uint32_t>(data.size()), params_of(Config{}));
    REQUIRE(decoded == data);
}

TEST(error_sparse_header_without_params) {
    // The payload header may not enable sparse tables when the parameter
    // block does not carry the permission.
    const std::vector<std::byte> data = text_bytes(5000);
    Config config;
    config.sparse_tables = true;
    config.adaptive = false;
    config.rep = true;
    config.lit_ctx_bits = 1;
    const std::vector<std::byte> payload = compress_ok(data, config);
    REQUIRE((std::to_integer<std::uint8_t>(payload[1]) &
             digamma::codec::dglz2::kHdrFlagSparseTables) != 0);
    const std::uint32_t size = static_cast<std::uint32_t>(data.size());

    digamma::codec::dglz2::CodecParams no_permission = params_of(config);
    no_permission.flags = static_cast<std::uint8_t>(
        no_permission.flags & ~digamma::codec::dglz2::kFlagSparseTables);
    REQUIRE_EQ(decompress(payload, size, no_permission).status, Status::kInvalid);

    // With the permission the same payload decodes.
    REQUIRE(decompress_ok(payload, size, params_of(config)) == data);
}

TEST(error_order1_truncated_presence_bitmap) {
    // The order-1 bitmap is 32 bytes: a cut inside it is truncated, not invalid.
    const std::vector<std::byte> data = text_bytes(20000);
    Config config;
    config.adaptive = false;
    config.lit_ctx_bits = 8;
    std::vector<std::byte> payload = compress_ok(data, config);
    payload.resize(16 + 10);
    REQUIRE_EQ(decompress(payload, static_cast<std::uint32_t>(data.size()), params_of(config)).status,
               Status::kTruncated);
}

TEST(error_order1_corrupt_context_table) {
    const std::vector<std::byte> data = text_bytes(20000);
    Config config;
    config.adaptive = false;
    config.lit_ctx_bits = 8;
    config.sparse_tables = false;  // the first table's frequencies start at tables_offset
    std::vector<std::byte> payload = compress_ok(data, config);
    const Layout layout = layout_of(payload, 8);
    const std::uint16_t frequency = load_u16(payload, layout.tables_offset);
    const std::uint16_t patched = static_cast<std::uint16_t>(frequency + 1);
    payload[layout.tables_offset] = static_cast<std::byte>(patched & 0xFFu);
    payload[layout.tables_offset + 1] = static_cast<std::byte>((patched >> 8) & 0xFFu);
    REQUIRE_EQ(decompress(payload, static_cast<std::uint32_t>(data.size()), params_of(config)).status,
               Status::kInvalid);
}

TEST(error_order1_missing_escape_table) {
    // Context 0 is the fallback target: removing its table (and its presence
    // bit, keeping the rest aligned) must be rejected as corrupt.
    const std::vector<std::byte> data = text_bytes(20000);
    Config config;
    config.adaptive = false;
    config.lit_ctx_bits = 8;
    config.sparse_tables = false;
    std::vector<std::byte> payload = compress_ok(data, config);
    const Layout layout = layout_of(payload, 8);
    REQUIRE((std::to_integer<std::uint8_t>(payload[layout.bitmap_offset]) & 0x01u) != 0);
    payload.erase(payload.begin() + static_cast<std::ptrdiff_t>(layout.tables_offset),
                  payload.begin() + static_cast<std::ptrdiff_t>(layout.tables_offset + 512));
    payload[layout.bitmap_offset] = static_cast<std::byte>(
        std::to_integer<std::uint8_t>(payload[layout.bitmap_offset]) & ~0x01u);
    REQUIRE_EQ(decompress(payload, static_cast<std::uint32_t>(data.size()), params_of(config)).status,
               Status::kCorrupt);
}

TEST(error_parse_backend_tail_token_is_validated) {
    // A zero-length token at position == size is not trusted: the codec falls
    // back to the CPU parser.
    const std::vector<std::byte> data = text_bytes(1000);
    TailTokenParseBackend backend;
    const auto with_backend = digamma::codec::dglz2::compress(data, Config{}, nullptr, &backend);
    REQUIRE_EQ(with_backend.status, Status::kOk);
    const auto without_backend = digamma::codec::dglz2::compress(data, Config{});
    REQUIRE_EQ(without_backend.status, Status::kOk);
    REQUIRE(with_backend.bytes == without_backend.bytes);
}

TEST(error_parse_backend_rep_tokens_are_validated) {
    // In-bounds tokens whose REP code contradicts the MTF state are rejected
    // too: the payload must be the CPU one, not a stream that decodes to other
    // bytes.
    const std::vector<std::byte> data = text_bytes(1000);
    LyingRepParseBackend backend;
    const auto with_backend = digamma::codec::dglz2::compress(data, Config{}, nullptr, &backend);
    REQUIRE_EQ(with_backend.status, Status::kOk);
    const auto without_backend = digamma::codec::dglz2::compress(data, Config{});
    REQUIRE_EQ(without_backend.status, Status::kOk);
    REQUIRE(with_backend.bytes == without_backend.bytes);
}

TEST(out_of_memory_is_reported) {
    const std::vector<std::byte> data = sample();
    const std::vector<std::byte> payload = sample_payload();
    const std::uint32_t size = static_cast<std::uint32_t>(data.size());
    const auto params = params_of(Config{});

    std::vector<std::byte> compressed(size * 2);
    std::vector<std::byte> restored(size);
    std::size_t written = 0;

    Status compress_status = Status::kOk;
    Status decompress_status = Status::kOk;
    Status compress_into_status = Status::kOk;
    Status decompress_into_status = Status::kOk;
    {
        // 4 KiB: above the STL proxy/small-object blocks, below the codec buffers.
        const FailWindow window(4096);
        compress_status = compress(data, Config{}).status;
        decompress_status = decompress(payload, size, params).status;
        compress_into_status = digamma::codec::dglz2::compress_into(data, compressed, written, Config{});
        decompress_into_status = digamma::codec::dglz2::decompress_into(payload, restored, params);
    }

    REQUIRE_EQ(compress_status, Status::kOutOfMemory);
    REQUIRE_EQ(decompress_status, Status::kOutOfMemory);
    REQUIRE_EQ(compress_into_status, Status::kOutOfMemory);
    REQUIRE_EQ(decompress_into_status, Status::kOutOfMemory);
}

TEST(stream_helpers_guard_large_shifts) {
    // segment_shift >= 32 must not reach the shift operator (UB); the header
    // parser rejects such shifts, the helpers only stay defined.
    using digamma::codec::dglz2::num_segments;
    using digamma::codec::dglz2::segment_of;
    REQUIRE_EQ(num_segments(123, 32), 1u);
    REQUIRE_EQ(num_segments(123, 64), 1u);
    REQUIRE_EQ(segment_of(123, 32), 0u);
    REQUIRE_EQ(segment_of(123, 64), 0u);
}

TEST(error_truncated_lit_bitmap) {
    const std::vector<std::byte> data = text_bytes(20000);
    Config config;
    config.adaptive = false;  // forces the LIT context model on
    std::vector<std::byte> payload = compress_ok(data, config);
    const Layout layout = layout_of(payload);
    REQUIRE((layout.header_flags & 0x04u) != 0);
    REQUIRE(layout.bitmap_bytes > 0);
    payload.resize(layout.bitmap_offset);  // header only: the bitmap is cut
    REQUIRE_EQ(decode_status(payload, static_cast<std::uint32_t>(data.size())), Status::kTruncated);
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
