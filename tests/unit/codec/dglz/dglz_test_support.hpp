#pragma once

// Helpers shared by the DGLZ unit tests: deterministic corpora, round-trip
// wrappers and a mirror of the payload layout for corruption tests.

#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "digamma/codec/dglz/dglz.hpp"
#include "test.hpp"

namespace dglz_test {

using digamma::codec::dglz::compress;
using digamma::codec::dglz::Config;
using digamma::codec::dglz::decompress;
using digamma::codec::dglz::Result;
using digamma::codec::dglz::Status;

// Lower-case hex, for byte-exact golden comparisons (a failing REQUIRE_EQ
// then prints the whole payload).
inline std::string to_hex(std::span<const std::byte> data) {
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

inline std::vector<std::byte> bytes_from(std::string_view text) {
    std::vector<std::byte> out;
    out.reserve(text.size());
    for (const char character : text) {
        out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(character)));
    }
    return out;
}

inline std::vector<std::byte> random_bytes(std::size_t count, std::uint32_t seed) {
    std::vector<std::byte> out;
    out.reserve(count);
    std::uint32_t state = seed;
    for (std::size_t index = 0; index < count; ++index) {
        state = state * 1664525u + 1013904223u;
        out.push_back(static_cast<std::byte>(state >> 24));
    }
    return out;
}

inline std::vector<std::byte> text_bytes(std::size_t count) {
    const std::string unit = "the quick brown fox jumps over the lazy dog. ";
    std::string text;
    text.reserve(count + unit.size());
    while (text.size() < count) {
        text.append(unit);
    }
    text.resize(count);
    return bytes_from(text);
}

inline std::vector<std::byte> json_bytes() {
    std::string json;
    for (int index = 0; index < 40; ++index) {
        json += R"({"id":)" + std::to_string(index) + R"(,"name":"entry-)" + std::to_string(index) +
                R"(","path":"C:\\projs\\Digamma\\docs\\DGLZ.md","size":123456,"tags":["alpha","beta","gamma"],)" +
                R"("nested":{"ok":true,"ratio":0.5234375,"values":[1,2,3,4,5,6,7,8]}})";
        json += '\n';
    }
    return bytes_from(json);
}

inline std::vector<std::byte> pattern_bytes(std::size_t count) {
    const std::string unit = "0123456789abcdef";
    std::vector<std::byte> out;
    out.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(unit[index % unit.size()])));
    }
    return out;
}

// Text followed by incompressible noise; always larger than one 64 KiB segment.
inline std::vector<std::byte> mixed_bytes() {
    std::vector<std::byte> data = text_bytes(100000);
    const std::vector<std::byte> noise = random_bytes(100000, 42);
    data.insert(data.end(), noise.begin(), noise.end());
    return data;
}

struct Corpus {
    std::string name;
    std::vector<std::byte> data;
};

// One entry per corner the codec has to survive. Built on demand because the
// 4 MiB entry is not cheap to copy around.
inline std::vector<Corpus> corpora() {
    std::vector<Corpus> out;
    out.push_back({"single_byte", {std::byte{0x5A}}});
    out.push_back({"text_5000", text_bytes(5000)});
    out.push_back({"json", json_bytes()});
    out.push_back({"random_64k", random_bytes(64 * 1024, 0xC0FFEEu)});
    out.push_back({"random_4m", random_bytes(4u << 20, 0xD00Du)});
    out.push_back({"a_1m", std::vector<std::byte>(1u << 20, std::byte{0x61})});
    out.push_back({"pattern_64k", pattern_bytes(64 * 1024)});
    out.push_back({"mixed_200k", mixed_bytes()});
    return out;
}

inline std::vector<std::byte> compress_ok(std::span<const std::byte> data, const Config& config) {
    Result result = compress(data, config);
    REQUIRE_EQ(result.status, Status::kOk);
    return std::move(result.bytes);
}

inline std::vector<std::byte> decompress_ok(std::span<const std::byte> payload, std::uint32_t expected_size,
                                           const Config& config) {
    Result result = decompress(payload, expected_size, config);
    REQUIRE_EQ(result.status, Status::kOk);
    return std::move(result.bytes);
}

// ---------------------------------------------------------------------------
// Payload layout mirror (docs/DGLZ.md) for corruption tests.
// ---------------------------------------------------------------------------

[[nodiscard]] inline std::uint16_t load_u16(std::span<const std::byte> data, std::size_t offset) {
    return static_cast<std::uint16_t>(std::to_integer<std::uint16_t>(data[offset]) |
                                      (std::to_integer<std::uint16_t>(data[offset + 1]) << 8));
}

[[nodiscard]] inline std::uint32_t load_u32(std::span<const std::byte> data, std::size_t offset) {
    std::uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
        value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(data[offset + index])) << (8 * index);
    }
    return value;
}

inline void store_u16(std::vector<std::byte>& data, std::size_t offset, std::uint16_t value) {
    data[offset] = static_cast<std::byte>(value & 0xFFu);
    data[offset + 1] = static_cast<std::byte>((value >> 8) & 0xFFu);
}

inline void store_u32(std::vector<std::byte>& data, std::size_t offset, std::uint32_t value) {
    for (int index = 0; index < 4; ++index) {
        data[offset + index] = static_cast<std::byte>((value >> (8 * index)) & 0xFFu);
    }
}

inline std::size_t popcount(std::uint8_t mask) {
    return static_cast<std::size_t>(std::popcount(mask));
}

struct Layout {
    std::uint8_t stream_mask = 0;
    std::uint32_t num_segments = 1;
    std::size_t tables_offset = 16;
    std::size_t directory_offset = 0;
    std::size_t entry_count = 0;
    std::size_t frames_offset = 0;
};

inline Layout layout_of(std::span<const std::byte> payload) {
    REQUIRE(payload.size() >= 16);
    Layout out;
    out.stream_mask = std::to_integer<std::uint8_t>(payload[9]);
    out.num_segments = load_u32(payload, 12);
    out.tables_offset = 16;
    out.directory_offset = out.tables_offset + popcount(out.stream_mask) * 512;
    out.entry_count = popcount(out.stream_mask) * static_cast<std::size_t>(out.num_segments);
    out.frames_offset = out.directory_offset + out.entry_count * 8;
    return out;
}

}  // namespace dglz_test
