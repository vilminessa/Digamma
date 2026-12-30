// Tests for the media wrapper codec (docs/MEDIA.md): the versioned envelope,
// recipe 0 through DGLZ2 and through the STORE fallback, truncation, corruption
// and the size limits.
//
// The payloads are built by a local writer below (not by serialize_payload) so
// the tests pin the format from the inside: a test that used the production
// serializer on both sides would only prove that it agrees with itself.

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "digamma/codec/media/media.hpp"
#include "payload.hpp"
#include "test.hpp"

namespace {

using digamma::codec::media::compress;
using digamma::codec::media::compress_v2_recipe0;
using digamma::codec::media::Config;
using digamma::codec::media::decompress;
using digamma::codec::media::detail::kMaxEntries;
using digamma::codec::media::detail::kStreamStored;
using digamma::codec::media::detail::parse_layout;
using digamma::codec::media::detail::PayloadLayout;
using digamma::codec::media::kPayloadVersion;
using digamma::codec::media::kRecipeDglz2;
using digamma::codec::media::params_of;
using digamma::codec::media::Result;
using digamma::codec::Status;

constexpr std::uint32_t kTestMaxBlock = 16u << 20;  // 16 MiB

std::vector<std::byte> bytes_from(std::string_view text) {
    std::vector<std::byte> out;
    out.reserve(text.size());
    for (const char character : text) {
        out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(character)));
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
    return bytes_from(text);
}

std::vector<std::byte> random_bytes(std::size_t count, std::uint32_t seed) {
    std::vector<std::byte> out;
    out.reserve(count);
    std::uint32_t state = seed;
    for (std::size_t index = 0; index < count; ++index) {
        state = state * 1664525u + 1013904223u;
        out.push_back(static_cast<std::byte>(state >> 24));
    }
    return out;
}

std::string to_hex(std::span<const std::byte> data) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(data.size() * 2);
    for (const std::byte value : data) {
        const std::uint8_t byte = std::to_integer<std::uint8_t>(value);
        out.push_back(kDigits[byte >> 4]);
        out.push_back(kDigits[byte & 0x0Fu]);
    }
    return out;
}

// Strict lower-case hex, whitespace ignored.
std::vector<std::byte> bytes_from_hex(std::string_view text) {
    const auto nibble = [](char character) -> std::uint8_t {
        if (character >= '0' && character <= '9') {
            return static_cast<std::uint8_t>(character - '0');
        }
        if (character >= 'a' && character <= 'f') {
            return static_cast<std::uint8_t>(character - 'a' + 10);
        }
        return 0xFF;
    };
    std::vector<std::byte> out;
    std::uint8_t high = 0;
    bool have_high = false;
    for (const char character : text) {
        if (character == ' ' || character == '\n') {
            continue;
        }
        const std::uint8_t value = nibble(character);
        REQUIRE(value != 0xFF);
        if (!have_high) {
            high = value;
            have_high = true;
        } else {
            out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>((high << 4) | value)));
            have_high = false;
        }
    }
    REQUIRE(!have_high);
    return out;
}

void append_varint(std::vector<std::byte>& out, std::uint64_t value) {
    while (value >= 0x80) {
        out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>((value & 0x7Fu) | 0x80u)));
        value >>= 7;
    }
    out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(value)));
}

struct TestStream {
    std::uint64_t raw_size = 0;
    std::vector<std::byte> bytes;
    // Overrides the encoded comp_size (default: bytes.size()); tests use it to
    // break the comp/raw invariants without changing the actual bytes. An
    // optional (not a sentinel) so 2^64 - 1 stays expressible.
    std::optional<std::uint64_t> comp_size;
};

struct TestEntry {
    std::uint64_t original_size = 0;
    std::uint8_t recipe_id = kRecipeDglz2;
    std::uint8_t stream_flags = 0;
    std::vector<TestStream> streams;
};

// Hand-rolled envelope writer (docs/MEDIA.md §4). It always writes the recipe 0
// header shape (one stream_flags byte); entries with another recipe are built
// by patching the recipe byte afterwards.
std::vector<std::byte> build_payload(std::span<const TestEntry> entries,
                                    std::uint8_t version = kPayloadVersion,
                                    std::uint8_t flags = 0) {
    std::vector<std::byte> out;
    out.push_back(static_cast<std::byte>(version));
    out.push_back(static_cast<std::byte>(flags));
    append_varint(out, entries.size());
    for (const TestEntry& entry : entries) {
        append_varint(out, entry.original_size);
        out.push_back(static_cast<std::byte>(entry.recipe_id));
        out.push_back(static_cast<std::byte>(entry.stream_flags));
        out.push_back(static_cast<std::byte>(entry.streams.size()));
        for (const TestStream& stream : entry.streams) {
            append_varint(out, stream.raw_size);
            append_varint(out, stream.comp_size.value_or(stream.bytes.size()));
        }
    }
    for (const TestEntry& entry : entries) {
        for (const TestStream& stream : entry.streams) {
            out.insert(out.end(), stream.bytes.begin(), stream.bytes.end());
        }
    }
    return out;
}

Status decode_status(std::span<const std::byte> payload, std::uint32_t expected,
                     std::uint32_t max_block = kTestMaxBlock) {
    return decompress(payload, expected, params_of(Config{}), max_block).status;
}

// A valid recipe 0 payload around one inner stream, with the entry fields the
// caller asks for (so corruption tests state the exact broken field).
std::vector<std::byte> one_entry_payload(std::uint64_t original_size, std::uint8_t stream_flags,
                                        std::uint64_t raw_size, std::vector<std::byte> bytes) {
    TestEntry entry;
    entry.original_size = original_size;
    entry.stream_flags = stream_flags;
    entry.streams.push_back({raw_size, std::move(bytes)});
    return build_payload(std::span<const TestEntry>(&entry, 1));
}

// The inner DGLZ2 payload of a block (directly from the DGLZ2 encoder: the
// media encoder would apply its STORE fallback for small inputs).
std::vector<std::byte> inner_payload(std::span<const std::byte> data) {
    const digamma::codec::dglz2::Result compressed =
        digamma::codec::dglz2::compress(data, digamma::codec::dglz2::Config{});
    REQUIRE_EQ(compressed.status, Status::kOk);
    return compressed.bytes;
}

}  // namespace

// --- round trips ------------------------------------------------------------

TEST(roundtrip_all_lengths) {
    // Every length from 0 to 256: the envelope has no length-dependent branch
    // (varint widths 1 and 2, empty and non-empty streams) and both the DGLZ2
    // and the STORE path must round-trip.
    for (std::size_t length = 0; length <= 256; ++length) {
        const std::vector<std::byte> data = text_bytes(length);
        const Result compressed = compress(data);
        REQUIRE_EQ(compressed.status, Status::kOk);
        const Result restored = decompress(compressed.bytes, static_cast<std::uint32_t>(length),
                                           params_of(Config{}));
        REQUIRE_EQ(restored.status, Status::kOk);
        REQUIRE(restored.bytes == data);
    }
}

TEST(roundtrip_random_data_takes_the_store_path) {
    for (const std::size_t length : {0u, 1u, 2u, 3u, 7u, 16u, 100u, 4096u}) {
        const std::vector<std::byte> data = random_bytes(length, 0xC0FFEEu + static_cast<std::uint32_t>(length));
        const Result compressed = compress(data);
        REQUIRE_EQ(compressed.status, Status::kOk);
        PayloadLayout layout;
        REQUIRE_EQ(parse_layout(compressed.bytes, kTestMaxBlock, layout), Status::kOk);
        REQUIRE_EQ(layout.entries.size(), std::size_t{1});
        // Incompressible data is stored, never expanded.
        REQUIRE((layout.entries[0].stream_flags & kStreamStored) != 0);
        const Result restored = decompress(compressed.bytes, static_cast<std::uint32_t>(length),
                                           params_of(Config{}));
        REQUIRE_EQ(restored.status, Status::kOk);
        REQUIRE(restored.bytes == data);
    }
}

TEST(roundtrip_larger_blocks) {
    std::vector<std::pair<std::size_t, std::vector<std::byte>>> inputs;
    inputs.emplace_back(1000, text_bytes(1000));
    inputs.emplace_back(65536, text_bytes(65536));
    inputs.emplace_back(100000, text_bytes(100000));
    inputs.emplace_back(1u << 20, std::vector<std::byte>(1u << 20, std::byte{0x61}));
    for (const auto& [length, data] : inputs) {
        const Result compressed = compress(data);
        REQUIRE_EQ(compressed.status, Status::kOk);
        const Result restored = decompress(compressed.bytes, static_cast<std::uint32_t>(length),
                                           params_of(Config{}));
        REQUIRE_EQ(restored.status, Status::kOk);
        REQUIRE(restored.bytes == data);
    }
}

TEST(roundtrip_with_store_fallback_disabled) {
    // The decoder accepts the DGLZ2 stream even when it is larger than the
    // input; store_fallback only changes the encoder's choice.
    for (const std::size_t length : {0u, 1u, 5u, 100u, 5000u}) {
        const std::vector<std::byte> data = length == 5000 ? text_bytes(length) : random_bytes(length, 7u);
        Config config;
        config.store_fallback = false;
        const Result compressed = compress(data, config);
        REQUIRE_EQ(compressed.status, Status::kOk);
        PayloadLayout layout;
        REQUIRE_EQ(parse_layout(compressed.bytes, kTestMaxBlock, layout), Status::kOk);
        if (length != 0) {
            REQUIRE_EQ(layout.entries[0].stream_flags, std::uint8_t{0});
        }
        const Result restored = decompress(compressed.bytes, static_cast<std::uint32_t>(length),
                                           params_of(Config{}));
        REQUIRE_EQ(restored.status, Status::kOk);
        REQUIRE(restored.bytes == data);
    }
}

TEST(multi_entry_payload_decodes_in_order) {
    const std::vector<std::byte> text = text_bytes(5000);
    const std::vector<std::byte> noise = random_bytes(1000, 0xBADu);
    const std::vector<std::byte> text_stream = inner_payload(text);

    TestEntry first;
    first.original_size = text.size();
    first.streams.push_back({text.size(), text_stream});
    TestEntry second;
    second.original_size = noise.size();
    second.stream_flags = kStreamStored;
    second.streams.push_back({noise.size(), noise});
    const std::vector<TestEntry> entries{first, second};

    const std::vector<std::byte> payload = build_payload(entries);
    const std::uint32_t expected = static_cast<std::uint32_t>(text.size() + noise.size());
    const Result restored = decompress(payload, expected, params_of(Config{}), kTestMaxBlock);
    REQUIRE_EQ(restored.status, Status::kOk);
    std::vector<std::byte> expected_bytes = text;
    expected_bytes.insert(expected_bytes.end(), noise.begin(), noise.end());
    REQUIRE(restored.bytes == expected_bytes);
}

// --- golden vectors ---------------------------------------------------------

TEST(golden_stored_payload) {
    // "hello" is too small for DGLZ2 to shrink (its header alone is 16 bytes),
    // so the encoder emits the STORE fallback. Bytes (docs/MEDIA.md §10):
    //   version 1 | flags 0 | entry_count 1 | original_size 5 | recipe 0 |
    //   stream_flags STREAM_STORED | stream_count 1 | raw 5 | comp 5 | "hello"
    const std::vector<std::byte> hello = bytes_from("hello");
    const Result compressed = compress(hello);
    REQUIRE_EQ(compressed.status, Status::kOk);
    REQUIRE_EQ(to_hex(compressed.bytes), std::string("01000105000101050568656c6c6f"));

    const Result restored = decompress(compressed.bytes, 5, params_of(Config{}));
    REQUIRE_EQ(restored.status, Status::kOk);
    REQUIRE(restored.bytes == hello);
}

TEST(golden_empty_payload) {
    const Result compressed = compress({});
    REQUIRE_EQ(compressed.status, Status::kOk);
    REQUIRE_EQ(to_hex(compressed.bytes), std::string("010001000001010000"));
    const Result restored = decompress(compressed.bytes, 0, params_of(Config{}));
    REQUIRE_EQ(restored.status, Status::kOk);
    REQUIRE(restored.bytes.empty());
}

TEST(v2_recipe0_helper_preserves_legacy_v1_compress) {
    const std::vector<std::byte> raw = text_bytes(8192);
    const Result legacy = compress(raw);
    const Result v2 = compress_v2_recipe0(raw);
    REQUIRE_EQ(legacy.status, Status::kOk);
    REQUIRE_EQ(v2.status, Status::kOk);
    REQUIRE_EQ(legacy.bytes[0], static_cast<std::byte>(kPayloadVersion));
    REQUIRE_EQ(v2.bytes[0], static_cast<std::byte>(digamma::codec::media::kPayloadVersion2));

    const Result old_decoded =
        decompress(legacy.bytes, static_cast<std::uint32_t>(raw.size()), params_of(Config{}));
    const Result new_decoded =
        decompress(v2.bytes, static_cast<std::uint32_t>(raw.size()), params_of(Config{}));
    REQUIRE_EQ(old_decoded.status, Status::kOk);
    REQUIRE_EQ(new_decoded.status, Status::kOk);
    REQUIRE(old_decoded.bytes == raw);
    REQUIRE(new_decoded.bytes == raw);
}

TEST(golden_recipe0_dglz2_stream) {
    // Recipe 0 with the DGLZ2 stream (STREAM_STORED clear): the inner payload
    // is the DGLZ2 encoding of the single byte 0x5A, pinned once from the
    // reference encoder. The pin is decode-only: it must stay acceptable when
    // the DGLZ2 encoder's choices change, so a DGLZ2 golden regeneration never
    // touches the media envelope.
    constexpr std::string_view kInnerHex =
        "020100000100000010030000010000000000000000000000000000000000000000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "000000000010000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "000000100000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000001000000440000000100000044000000"
        "010000000000800000008000000080000000800000008000000080000000800000008000000000000000000000000000"
        "000000000000000000000000000000000000000001000000000080000000800000008000000080000000800000008000"
        "00008000000080000000000000000000000000000000000000000000000000000000000000000000";
    const std::vector<std::byte> inner = bytes_from_hex(kInnerHex);
    REQUIRE_EQ(to_hex(inner), std::string(kInnerHex));

    const std::vector<std::byte> data{std::byte{0x5A}};
    const std::vector<std::byte> payload = one_entry_payload(data.size(), 0, data.size(), inner);
    const Result restored = decompress(payload, 1, params_of(Config{}));
    REQUIRE_EQ(restored.status, Status::kOk);
    REQUIRE(restored.bytes == data);
}

// --- truncation and corruption ---------------------------------------------

TEST(truncation_of_every_prefix_fails) {
    for (const bool compressible : {true, false}) {
        const std::vector<std::byte> data =
            compressible ? text_bytes(400) : random_bytes(200, 0x5EEDu);
        const Result compressed = compress(data);
        REQUIRE_EQ(compressed.status, Status::kOk);
        for (std::size_t length = 0; length < compressed.bytes.size(); ++length) {
            const std::span<const std::byte> prefix(compressed.bytes.data(), length);
            const Status status = decode_status(prefix, static_cast<std::uint32_t>(data.size()));
            REQUIRE(status != Status::kOk);
            REQUIRE((status == Status::kTruncated || status == Status::kInvalid ||
                     status == Status::kCorrupt || status == Status::kUnsupported));
        }
    }
}

TEST(empty_payload_is_truncated) {
    REQUIRE_EQ(decode_status({}, 1), Status::kTruncated);
}

TEST(corruption_of_every_byte_fails_cleanly) {
    // One byte of a valid DGLZ2-stream payload is flipped at a time: every
    // mutation must be rejected (never crash, never decode as kOk).
    const std::vector<std::byte> data = text_bytes(4000);
    const Result compressed = compress(data);
    REQUIRE_EQ(compressed.status, Status::kOk);
    for (std::size_t index = 0; index < compressed.bytes.size(); ++index) {
        std::vector<std::byte> payload = compressed.bytes;
        payload[index] = static_cast<std::byte>(
            std::to_integer<std::uint8_t>(payload[index]) ^ 0x5Au);
        const Result restored =
            decompress(payload, static_cast<std::uint32_t>(data.size()), params_of(Config{}),
                       kTestMaxBlock);
        if (restored.status == Status::kOk) {
            std::printf("[ DBG ] byte %zu decoded as kOk\n", index);
        }
        REQUIRE(restored.status != Status::kOk);
    }
}

TEST(corrupt_version_and_flags) {
    const std::vector<std::byte> data = text_bytes(100);
    const Result compressed = compress(data);
    REQUIRE_EQ(compressed.status, Status::kOk);

    std::vector<std::byte> payload = compressed.bytes;
    payload[0] = std::byte{3};  // unknown payload version (v2 is now defined)
    REQUIRE_EQ(decode_status(payload, 100), Status::kUnsupported);

    payload = compressed.bytes;
    payload[1] = std::byte{0x01};  // reserved payload flag bit
    REQUIRE_EQ(decode_status(payload, 100), Status::kUnsupported);
}

TEST(corrupt_recipe_id) {
    TestEntry entry;
    entry.original_size = 4;
    entry.streams.push_back({4, bytes_from("abcd")});
    std::vector<std::byte> payload = build_payload(std::span<const TestEntry>(&entry, 1));
    // version, flags, entry_count, original_size, then recipe_id.
    const std::size_t recipe_offset = 2 + 1 + 1;
    REQUIRE_EQ(payload[recipe_offset], std::byte{0});
    payload[recipe_offset] = std::byte{1};
    REQUIRE_EQ(decode_status(payload, 4), Status::kUnsupported);
}

TEST(corrupt_stream_flags) {
    const std::vector<std::byte> payload = one_entry_payload(4, 0x02, 4, bytes_from("abcd"));
    REQUIRE_EQ(decode_status(payload, 4), Status::kUnsupported);
}

TEST(corrupt_stream_count) {
    TestEntry entry;
    entry.original_size = 4;
    entry.streams.push_back({4, bytes_from("abcd")});
    std::vector<std::byte> payload = build_payload(std::span<const TestEntry>(&entry, 1));
    // version, flags, entry_count, original_size, recipe, stream_flags, stream_count.
    const std::size_t count_offset = 2 + 1 + 1 + 1 + 1;
    REQUIRE_EQ(payload[count_offset], std::byte{1});
    payload[count_offset] = std::byte{0};
    REQUIRE_EQ(decode_status(payload, 4), Status::kInvalid);
}

TEST(corrupt_entry_count) {
    // entry_count = 0.
    REQUIRE_EQ(decode_status(build_payload({}), 0), Status::kInvalid);

    // A huge count is rejected by the v1 limit before anything is read.
    std::vector<std::byte> payload{std::byte{kPayloadVersion}, std::byte{0}};
    append_varint(payload, 0xFFFFFFFFu);
    REQUIRE_EQ(decode_status(payload, 4), Status::kInvalid);

    // A plausible count with a short payload is bounded by the remaining
    // bytes: nothing is allocated for entries that cannot be there.
    payload = {std::byte{kPayloadVersion}, std::byte{0}};
    append_varint(payload, 100);
    payload.resize(payload.size() + 10, std::byte{0});
    REQUIRE_EQ(decode_status(payload, 4), Status::kTruncated);

    // Above the v1 limit, with enough bytes for the allocation guard to pass.
    payload = {std::byte{kPayloadVersion}, std::byte{0}};
    append_varint(payload, kMaxEntries + 1);
    payload.resize(payload.size() + (kMaxEntries + 1) * 5, std::byte{0});
    REQUIRE_EQ(decode_status(payload, 4), Status::kInvalid);
}

TEST(corrupt_non_canonical_varint) {
    // entry_count = 1 written as 0x81 0x00 (overlong).
    const std::vector<std::byte> payload{std::byte{kPayloadVersion}, std::byte{0}, std::byte{0x81},
                                         std::byte{0x00}};
    REQUIRE_EQ(decode_status(payload, 1), Status::kInvalid);
}

TEST(corrupt_overflowing_varint) {
    // Ten bytes with a continuation bit at the last position: no u64 fits.
    std::vector<std::byte> payload{std::byte{kPayloadVersion}, std::byte{0}};
    for (int index = 0; index < 10; ++index) {
        payload.push_back(std::byte{0xFF});
    }
    REQUIRE_EQ(decode_status(payload, 1), Status::kInvalid);

    // Ten bytes whose last byte carries bits above bit 63.
    payload = {std::byte{kPayloadVersion}, std::byte{0}};
    for (int index = 0; index < 9; ++index) {
        payload.push_back(std::byte{0xFF});
    }
    payload.push_back(std::byte{0x02});
    REQUIRE_EQ(decode_status(payload, 1), Status::kInvalid);
}

TEST(corrupt_raw_sum_mismatch) {
    // raw_size is one more than original_size: the per-stream bound trips first.
    REQUIRE_EQ(decode_status(one_entry_payload(4, 0, 5, bytes_from("abcd")), 5), Status::kInvalid);

    // Two streams that individually fit but sum above the entry size: the
    // record layout allows any count, but recipe 0 allows exactly one stream,
    // so the count check rejects the entry before the raw sum is ever read.
    // (The per-entry raw-sum check is unreachable for v1 payloads; it stays as
    // a defensive check in parse_layout.)
    TestEntry entry;
    entry.original_size = 4;
    entry.streams.push_back({2, bytes_from("ab")});
    entry.streams.push_back({3, bytes_from("cde")});
    std::vector<std::byte> payload = build_payload(std::span<const TestEntry>(&entry, 1));
    REQUIRE_EQ(decode_status(payload, 4), Status::kInvalid);

    // Sum below original_size with a single stream: entry_raw != original.
    REQUIRE_EQ(decode_status(one_entry_payload(5, 0, 4, bytes_from("abcd")), 4), Status::kCorrupt);
}

TEST(corrupt_comp_sum_mismatch) {
    // comp_size is one byte short: the leftover data byte is a trailing byte.
    TestEntry trailing;
    trailing.original_size = 4;
    trailing.streams.push_back({4, bytes_from("abcd"), 3});
    REQUIRE_EQ(decode_status(build_payload(std::span<const TestEntry>(&trailing, 1)), 4),
               Status::kCorrupt);

    // comp_size is one byte long: the stream data is short.
    TestEntry short_data;
    short_data.original_size = 4;
    short_data.streams.push_back({4, bytes_from("abc"), 4});
    REQUIRE_EQ(decode_status(build_payload(std::span<const TestEntry>(&short_data, 1)), 4),
               Status::kTruncated);
}

TEST(corrupt_comp_sum_overflow) {
    // Regression: comp1 = R + 1 (R = stream data bytes after the table) and
    // comp2 = 2^64 - 1. The running sum wraps to exactly R, so the exact sum
    // check passes and the first slice would run past the payload (OOB read).
    // The overflow-checked add must report kTruncated instead.
    TestEntry first;
    first.original_size = 5;
    first.stream_flags = kStreamStored;
    first.streams.push_back({5, bytes_from("abcd"), 5});  // 4 data bytes, comp = R + 1
    TestEntry second;
    second.original_size = 1;
    second.streams.push_back({1, {}, std::numeric_limits<std::uint64_t>::max()});
    const std::vector<TestEntry> entries{first, second};

    const std::vector<std::byte> payload = build_payload(entries);
    REQUIRE_EQ(decode_status(payload, 6), Status::kTruncated);
}

TEST(corrupt_trailing_byte) {
    std::vector<std::byte> payload = one_entry_payload(4, kStreamStored, 4, bytes_from("abcd"));
    payload.push_back(std::byte{0});
    REQUIRE_EQ(decode_status(payload, 4), Status::kCorrupt);
}

TEST(corrupt_expected_size_mismatch) {
    const std::vector<std::byte> payload = one_entry_payload(4, kStreamStored, 4, bytes_from("abcd"));
    REQUIRE_EQ(decode_status(payload, 5), Status::kCorrupt);
    REQUIRE_EQ(decode_status(payload, 3), Status::kCorrupt);
    REQUIRE_EQ(decode_status(payload, 4), Status::kOk);
}

TEST(corrupt_stored_size_mismatch) {
    // STREAM_STORED promises comp_size == raw_size.
    REQUIRE_EQ(decode_status(one_entry_payload(5, kStreamStored, 5, bytes_from("abcd")), 5),
               Status::kCorrupt);
}

TEST(corrupt_zero_raw_with_bytes) {
    TestEntry entry;
    entry.original_size = 3;
    entry.streams.push_back({0, bytes_from("abc")});
    const std::vector<std::byte> payload = build_payload(std::span<const TestEntry>(&entry, 1));
    REQUIRE_EQ(decode_status(payload, 3), Status::kInvalid);

    // The reverse: a stream that promises output but carries no bytes.
    TestEntry empty_with_comp;
    empty_with_comp.original_size = 3;
    empty_with_comp.streams.push_back({3, {}, 0});
    REQUIRE_EQ(decode_status(build_payload(std::span<const TestEntry>(&empty_with_comp, 1)), 3),
               Status::kInvalid);
}

TEST(corrupt_inner_stream) {
    // 64 KiB of text is large enough that DGLZ2 actually shrinks it.
    const std::vector<std::byte> data = text_bytes(64 * 1024);
    const std::vector<std::byte> stream = inner_payload(data);
    // The DGLZ2 stream is one byte short: its own validation reports it.
    std::vector<std::byte> cut = stream;
    cut.pop_back();
    const Status cut_status = decode_status(one_entry_payload(data.size(), 0, data.size(), cut),
                                            static_cast<std::uint32_t>(data.size()));
    REQUIRE(cut_status != Status::kOk);

    // A trailing byte inside the stream: DGLZ2 rejects unconsumed bytes.
    std::vector<std::byte> extended = stream;
    extended.push_back(std::byte{0});
    REQUIRE_EQ(decode_status(one_entry_payload(data.size(), 0, data.size(), extended),
                             static_cast<std::uint32_t>(data.size())),
               Status::kCorrupt);
}

TEST(corrupt_dglz2_stream_without_recipe_flag) {
    // STREAM_STORED cleared on raw bytes: the inner DGLZ2 parser rejects them.
    REQUIRE_EQ(decode_status(one_entry_payload(5, 0, 5, bytes_from("hello")), 5), Status::kInvalid);
}

// --- limits and parameters --------------------------------------------------

TEST(limits_are_enforced_before_decoding) {
    // expected_size above the caller's block limit.
    const std::vector<std::byte> payload = one_entry_payload(100, kStreamStored, 100, text_bytes(100));
    REQUIRE_EQ(decode_status(payload, 100, 99), Status::kInvalid);

    // An entry above the block limit.
    REQUIRE_EQ(decode_status(one_entry_payload(kTestMaxBlock + 1, kStreamStored, 1, {std::byte{0}}),
                             kTestMaxBlock, kTestMaxBlock),
               Status::kInvalid);

    // Sum of entries above the block limit: each entry fits on its own and
    // expected_size (700) is within the limit, so only the per-entry sum check
    // can reject it (expected_size = 1200 would be rejected by the earlier
    // expected_size <= max_block_size test instead).
    constexpr std::uint32_t kSmallLimit = 1024;
    TestEntry first;
    first.original_size = 600;
    first.stream_flags = kStreamStored;
    first.streams.push_back({600, std::vector<std::byte>(600, std::byte{0x61})});
    const TestEntry second = first;
    const std::vector<TestEntry> entries{first, second};
    REQUIRE_EQ(decode_status(build_payload(entries), 700, kSmallLimit), Status::kInvalid);

    // Compress rejects oversized input and an empty maximum.
    const std::vector<std::byte> oversized(kTestMaxBlock + 1, std::byte{0});
    Config config;
    config.max_block_size = kTestMaxBlock;
    REQUIRE_EQ(compress(oversized, config).status, Status::kInvalid);
    config.max_block_size = 0;
    REQUIRE_EQ(compress(bytes_from("x"), config).status, Status::kInvalid);
}

TEST(params_are_validated) {
    const std::vector<std::byte> payload = one_entry_payload(4, kStreamStored, 4, bytes_from("abcd"));
    auto params = params_of(Config{});
    params.dglz2_params.lanes = 0;
    REQUIRE_EQ(decompress(payload, 4, params).status, Status::kInvalid);

    // An unknown parameter version is a later format, not corruption: it is
    // classified before valid().
    params = params_of(Config{});
    params.dglz2_params.version = 99;
    REQUIRE_EQ(decompress(payload, 4, params).status, Status::kUnsupported);

    params = params_of(Config{});
    params.dglz2_params.dist_mode = 1;
    REQUIRE_EQ(decompress(payload, 4, params).status, Status::kUnsupported);

    // The 24-byte block is DGLZ2's: its version rule applies unchanged.
    std::vector<std::byte> encoded;
    digamma::codec::dglz2::Config v2_dglz2;
    v2_dglz2.lit_ctx_bits = 3;
    v2_dglz2.sparse_tables = false;
    digamma::codec::media::Params v2_params = params_of(Config{});
    v2_params.dglz2_params = digamma::codec::dglz2::params_of(v2_dglz2);
    REQUIRE_EQ(digamma::codec::media::encode_params(v2_params, encoded), Status::kOk);
    REQUIRE_EQ(encoded.size(), digamma::codec::media::kCodecParamsSize);
    encoded[0] = std::byte{2};  // a v2 dense block
    digamma::codec::media::Params parsed;
    REQUIRE_EQ(digamma::codec::media::decode_params(encoded, parsed), Status::kOk);
    encoded[0] = std::byte{3};  // sparse/order-1 capable version
    REQUIRE_EQ(digamma::codec::media::decode_params(encoded, parsed), Status::kOk);
    encoded[0] = std::byte{4};  // a later version
    REQUIRE_EQ(digamma::codec::media::decode_params(encoded, parsed), Status::kUnsupported);
    REQUIRE_EQ(digamma::codec::media::decode_params(std::span<const std::byte>(encoded).first(23), parsed),
               Status::kTruncated);
    encoded[0] = std::byte{2};
    encoded.push_back(std::byte{0});
    REQUIRE_EQ(digamma::codec::media::decode_params(encoded, parsed), Status::kInvalid);
}

// --- internal envelope ------------------------------------------------------

TEST(serialize_and_parse_layout_roundtrip) {
    const std::vector<std::byte> text = text_bytes(64 * 1024);
    const std::vector<std::byte> stream = inner_payload(text);
    const std::vector<std::byte> noise = random_bytes(50, 3u);

    const digamma::codec::media::detail::StreamInput first_stream{text.size(), stream};
    const digamma::codec::media::detail::StreamInput second_stream{noise.size(), noise};
    const std::array<digamma::codec::media::detail::StreamInput, 1> first_streams{first_stream};
    const std::array<digamma::codec::media::detail::StreamInput, 1> second_streams{second_stream};
    const std::array<digamma::codec::media::detail::EntryInput, 2> entries{{
        {text.size(), kRecipeDglz2, 0, first_streams},
        {noise.size(), kRecipeDglz2, kStreamStored, second_streams},
    }};

    std::vector<std::byte> payload;
    REQUIRE_EQ(digamma::codec::media::detail::serialize_payload(entries, payload), Status::kOk);

    PayloadLayout layout;
    REQUIRE_EQ(parse_layout(payload, kTestMaxBlock, layout), Status::kOk);
    REQUIRE_EQ(layout.version, kPayloadVersion);
    REQUIRE_EQ(layout.flags, std::uint8_t{0});
    REQUIRE_EQ(layout.entries.size(), std::size_t{2});
    REQUIRE_EQ(layout.entries[0].original_size, text.size());
    REQUIRE_EQ(layout.entries[0].stream_flags, std::uint8_t{0});
    REQUIRE_EQ(layout.entries[0].streams[0].raw_size, text.size());
    REQUIRE_EQ(layout.entries[0].streams[0].comp_size, stream.size());
    REQUIRE_EQ(layout.entries[1].stream_flags, kStreamStored);
    REQUIRE_EQ(layout.data_offset + layout.data_size, payload.size());
}
