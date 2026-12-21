#pragma once

// Input layouts shared by the fuzz harnesses and the seed corpus generator.
//
// A harness must accept arbitrary bytes, so it parses a tiny preamble that
// describes the structure it hands to the decoder. The generator builds the
// same layout from real encoder output, which is what makes the seeds valid.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/detail/lz/header.hpp"
#include "digamma/codec/detail/lz/streams.hpp"

namespace fuzz {

namespace lz = digamma::codec::lz;

// LZ decode input:
//   u8      segment selector: bit0 set => segment_shift 16, clear => 0
//   u8      flags: bit0 window_block, bit1 table_per_segment
//   u32     uncompressed_size (little-endian; the harness clamps it)
//   u32[6]  stream lengths in LZ stream order (little-endian)
//   ...     stream bytes in that order; the harness truncates the tail
inline constexpr std::size_t kLzInputPreamble = 2 + 4 + 4 * 6;

[[nodiscard]] inline std::uint32_t load_u32(std::span<const std::byte> data, std::size_t offset) noexcept {
    std::uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
        value |= static_cast<std::uint32_t>(
                     std::to_integer<std::uint8_t>(data[offset + static_cast<std::size_t>(index)]))
                 << (8 * index);
    }
    return value;
}

inline void append_u32(std::vector<std::byte>& out, std::uint32_t value) {
    for (int index = 0; index < 4; ++index) {
        out.push_back(static_cast<std::byte>((value >> (8 * index)) & 0xFFu));
    }
}

// Serialises a header and six token streams into the layout above.
[[nodiscard]] inline std::vector<std::byte> make_lz_input(const lz::LzStreams& streams, const lz::LzHeader& header) {
    std::vector<std::byte> out;
    out.reserve(kLzInputPreamble + streams.total_size());
    out.push_back(static_cast<std::byte>(header.segment_shift == 16 ? 1 : 0));
    std::uint8_t flags = 0;
    if (header.window_block) {
        flags = static_cast<std::uint8_t>(flags | 1u);
    }
    if (header.table_per_segment) {
        flags = static_cast<std::uint8_t>(flags | 2u);
    }
    out.push_back(static_cast<std::byte>(flags));
    append_u32(out, header.uncompressed_size);
    for (std::size_t index = 0; index < lz::kStreamCount; ++index) {
        append_u32(out, static_cast<std::uint32_t>(streams.data[index].size()));
    }
    for (std::size_t index = 0; index < lz::kStreamCount; ++index) {
        out.insert(out.end(), streams.data[index].begin(), streams.data[index].end());
    }
    return out;
}

struct LzInput {
    lz::LzHeader header;
    lz::LzStreams streams;
};

// Parses the layout above. Never fails: a short input yields a header with the
// default fields and empty streams, which the decoder handles like any other
// malformed block.
[[nodiscard]] inline LzInput parse_lz_input(std::span<const std::byte> data, std::uint32_t max_uncompressed) {
    LzInput result;
    if (data.size() < kLzInputPreamble) {
        return result;
    }
    lz::LzHeader& header = result.header;
    header.segment_shift =
        (std::to_integer<std::uint8_t>(data[0]) & 1u) != 0 ? std::uint8_t{16} : std::uint8_t{0};
    const std::uint8_t flags = std::to_integer<std::uint8_t>(data[1]);
    header.window_block = (flags & 1u) != 0;
    header.table_per_segment = (flags & 2u) != 0;
    header.uncompressed_size = std::min(load_u32(data, 2), max_uncompressed);
    header.stream_mask = lz::kAllStreamsMask;
    header.num_segments = lz::num_segments(header.uncompressed_size, header.segment_shift);

    result.streams.resize_segments(header.num_segments);
    std::size_t cursor = kLzInputPreamble;
    for (std::size_t index = 0; index < lz::kStreamCount; ++index) {
        const std::uint32_t requested = load_u32(data, 6 + 4 * index);
        const std::size_t available = data.size() - cursor;
        const std::size_t length = std::min<std::size_t>(requested, available);
        const auto stream = static_cast<lz::StreamIndex>(index);
        const std::span<const std::byte> chunk = data.subspan(cursor, length);
        result.streams.stream(stream).assign(chunk.begin(), chunk.end());
        result.streams.segments(stream)[0] = static_cast<std::uint32_t>(length);
        cursor += length;
    }
    return result;
}

}  // namespace fuzz
