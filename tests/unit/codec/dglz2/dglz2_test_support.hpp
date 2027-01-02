#pragma once

// Helpers shared by the DGLZ2 unit tests: deterministic corpora, round-trip
// wrappers and a mirror of the payload layout for corruption tests.

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "digamma/codec/detail/dglz2/streams.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"
#include "digamma/codec/dglz2/params.hpp"
#include "test.hpp"

namespace dglz2_test {

using digamma::codec::dglz2::CodecParams;
using digamma::codec::dglz2::compress;
using digamma::codec::dglz2::Config;
using digamma::codec::dglz2::decompress;
using digamma::codec::dglz2::kV2MaxLitCtxBits;
using digamma::codec::dglz2::kStreamCount;
using digamma::codec::dglz2::params_of;
using digamma::codec::dglz2::Result;
using digamma::codec::dglz2::Status;

// Heavy dglz2 cases (max/optimal over full corpora) are expensive in Debug.
// Default: enabled, so normal local/CI runs keep full coverage. Set
// DIGAMMA_FAST_TESTS=1 to skip them (used by the CI fast profile).
inline bool heavy_tests_enabled() {
#if defined(_MSC_VER)
    char* value = nullptr;
    std::size_t length = 0;
    const bool fast = _dupenv_s(&value, &length, "DIGAMMA_FAST_TESTS") == 0 && value != nullptr &&
                      value[0] == '1' && value[1] == '\0';
    std::free(value);
    return !fast;
#else
    const char* value = std::getenv("DIGAMMA_FAST_TESTS");
    return !(value != nullptr && value[0] == '1' && value[1] == '\0');
#endif
}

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

inline std::vector<std::byte> bytes_from_hex(std::string_view hex) {
    REQUIRE(hex.size() % 2 == 0);
    const auto nibble = [](char digit) -> std::uint8_t {
        if (digit >= '0' && digit <= '9') {
            return static_cast<std::uint8_t>(digit - '0');
        }
        if (digit >= 'a' && digit <= 'f') {
            return static_cast<std::uint8_t>(digit - 'a' + 10);
        }
        if (digit >= 'A' && digit <= 'F') {
            return static_cast<std::uint8_t>(digit - 'A' + 10);
        }
        REQUIRE(false);
        return 0;
    };
    std::vector<std::byte> out;
    out.reserve(hex.size() / 2);
    for (std::size_t index = 0; index < hex.size(); index += 2) {
        out.push_back(static_cast<std::byte>((nibble(hex[index]) << 4) | nibble(hex[index + 1])));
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
                R"(","path":"C:\\projs\\Digamma\\docs\\DGLZ2.md","size":123456,"tags":["alpha","beta","gamma"],)" +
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

// Fixed-width records: the same distance repeats over and over, which is what
// the REP stream is for.
inline std::vector<std::byte> rep_bytes(std::size_t count) {
    std::string text;
    for (std::uint32_t index = 0; text.size() < count; ++index) {
        const std::string digits = std::to_string(index % 10000);
        text += "record " + std::string(4 - std::min<std::size_t>(4, digits.size()), '0') + digits +
                ": alpha beta gamma delta\n";
    }
    text.resize(count);
    return bytes_from(text);
}

// Varied prose: natural-language text where literals matter.
inline std::vector<std::byte> prose_bytes(std::size_t count) {
    std::string text;
    std::uint32_t line = 0;
    while (text.size() < count) {
        text += "Line " + std::to_string(line++) +
                ": the archive reader validates every extent against the block index before it "
                "touches the file, and the writer packs entries into solid blocks. ";
    }
    text.resize(count);
    return bytes_from(text);
}

// Repeats data until it has count bytes (truncated at the end).
inline std::vector<std::byte> repeat_to(std::vector<std::byte> data, std::size_t count) {
    std::vector<std::byte> out;
    out.reserve(count);
    while (out.size() < count) {
        const std::size_t chunk = std::min(count - out.size(), data.size());
        out.insert(out.end(), data.begin(), data.begin() + static_cast<std::ptrdiff_t>(chunk));
    }
    return out;
}

// Random bytes restricted to three high-bit classes (0x00, 0x40, 0x60): many
// literals and few LIT contexts, the shape the context heuristic looks for.
inline std::vector<std::byte> structured_random_bytes(std::size_t count, std::uint32_t seed) {
    std::vector<std::byte> out;
    out.reserve(count);
    std::uint32_t state = seed;
    for (std::size_t index = 0; index < count; ++index) {
        state = state * 1664525u + 1013904223u;
        const std::uint8_t base = index % 3 == 0 ? 0x00 : (index % 3 == 1 ? 0x40 : 0x60);
        out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(
            base | static_cast<std::uint8_t>((state >> 24) & 0x1Fu))));
    }
    return out;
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
    out.push_back({"rep_records", rep_bytes(64 * 1024)});
    return out;
}

inline std::vector<std::byte> compress_ok(std::span<const std::byte> data, const Config& config) {
    Result result = compress(data, config);
    REQUIRE_EQ(result.status, Status::kOk);
    return std::move(result.bytes);
}

inline std::vector<std::byte> decompress_ok(std::span<const std::byte> payload, std::uint32_t expected_size,
                                           const CodecParams& params) {
    Result result = decompress(payload, expected_size, params);
    REQUIRE_EQ(result.status, Status::kOk);
    return std::move(result.bytes);
}

// ---------------------------------------------------------------------------
// Payload layout mirror (docs/DGLZ2.md) for corruption tests.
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

inline void store_u32(std::vector<std::byte>& data, std::size_t offset, std::uint32_t value) {
    for (int index = 0; index < 4; ++index) {
        data[offset + index] = static_cast<std::byte>((value >> (8 * index)) & 0xFFu);
    }
}

inline std::size_t popcount(std::uint8_t mask) {
    return static_cast<std::size_t>(std::popcount(mask));
}

inline std::size_t presence_count(std::span<const std::uint8_t> presence) {
    std::size_t count = 0;
    for (const std::uint8_t byte : presence) {
        count += popcount(byte);
    }
    return count;
}

struct Layout {
    std::uint8_t header_flags = 0;
    std::uint8_t stream_mask = 0;
    std::uint32_t num_segments = 1;
    std::size_t bitmap_offset = 0;
    std::size_t bitmap_bytes = 0;
    std::array<std::uint8_t, 32> presence{};
    bool sparse_tables = false;
    std::size_t tables_offset = 0;
    std::size_t directory_offset = 0;
    std::size_t entry_count = 0;
    std::size_t frames_offset = 0;
};

// Serialised size of the table at `cursor`: 512 dense, 32 + 2K sparse.
inline std::size_t table_bytes_at(std::span<const std::byte> payload, std::size_t cursor, bool sparse) {
    if (!sparse) {
        return 512;
    }
    std::size_t present = 0;
    for (std::size_t byte = 0; byte < 32; ++byte) {
        present += popcount(std::to_integer<std::uint8_t>(payload[cursor + byte]));
    }
    return 32 + 2 * present;
}

inline Layout layout_of(std::span<const std::byte> payload, std::uint8_t lit_ctx_bits = kV2MaxLitCtxBits) {
    REQUIRE(payload.size() >= 16);
    Layout out;
    out.header_flags = std::to_integer<std::uint8_t>(payload[1]);
    out.stream_mask = std::to_integer<std::uint8_t>(payload[9]);
    out.num_segments = load_u32(payload, 12);
    out.sparse_tables = (out.header_flags & 0x10u) != 0;

    std::size_t cursor = 16;
    if ((out.header_flags & 0x04u) != 0) {
        const std::size_t context_count = std::size_t{1} << lit_ctx_bits;
        out.bitmap_offset = cursor;
        out.bitmap_bytes = (context_count + 7) / 8;
        for (std::size_t byte = 0; byte < out.bitmap_bytes; ++byte) {
            out.presence[byte] = std::to_integer<std::uint8_t>(payload[cursor + byte]);
        }
        cursor += out.bitmap_bytes;
    }
    out.tables_offset = cursor;
    for (std::size_t stream = 0; stream < kStreamCount; ++stream) {
        if ((out.stream_mask & (1u << stream)) == 0) {
            continue;
        }
        std::size_t count = 1;
        if (stream == 0 && (out.header_flags & 0x04u) != 0) {
            count = presence_count(out.presence);
        }
        for (std::size_t table = 0; table < count; ++table) {
            const std::size_t bytes = table_bytes_at(payload, cursor, out.sparse_tables);
            REQUIRE(cursor + bytes <= payload.size());
            cursor += bytes;
        }
    }
    out.directory_offset = cursor;
    out.entry_count = popcount(out.stream_mask) * static_cast<std::size_t>(out.num_segments);
    out.frames_offset = cursor + out.entry_count * 8;
    REQUIRE(out.frames_offset <= payload.size());
    return out;
}

// Per-stream sums of the directory raw sizes.
inline std::array<std::uint64_t, kStreamCount> stream_raw_totals(std::span<const std::byte> payload,
                                                                 const Layout& layout) {
    std::array<std::uint64_t, kStreamCount> totals{};
    std::size_t entry = 0;
    for (std::size_t stream = 0; stream < kStreamCount; ++stream) {
        if ((layout.stream_mask & (1u << stream)) == 0) {
            continue;
        }
        for (std::uint32_t segment = 0; segment < layout.num_segments; ++segment) {
            totals[stream] += load_u32(payload, layout.directory_offset + entry * 8);
            ++entry;
        }
    }
    return totals;
}

// Per-stream directory totals: raw is the number of symbols the stream
// carries, comp is what its frames occupy ("cooked") after rANS.
struct StreamTotals {
    std::array<std::uint64_t, kStreamCount> raw{};
    std::array<std::uint64_t, kStreamCount> comp{};
};

inline StreamTotals stream_totals(std::span<const std::byte> payload, const Layout& layout) {
    StreamTotals totals;
    std::size_t entry = 0;
    for (std::size_t stream = 0; stream < kStreamCount; ++stream) {
        if ((layout.stream_mask & (1u << stream)) == 0) {
            continue;
        }
        for (std::uint32_t segment = 0; segment < layout.num_segments; ++segment) {
            totals.raw[stream] += load_u32(payload, layout.directory_offset + entry * 8);
            totals.comp[stream] += load_u32(payload, layout.directory_offset + entry * 8 + 4);
            ++entry;
        }
    }
    return totals;
}

// The DGLZ2 streams in wire order (docs/DGLZ2.md §4.1).
inline const char* stream_name(std::size_t index) {
    static constexpr const char* kNames[kStreamCount] = {"LIT", "LL", "ML", "D0",
                                                         "D1",  "D2", "REP", "SLOT"};
    return kNames[index];
}

}  // namespace dglz2_test
