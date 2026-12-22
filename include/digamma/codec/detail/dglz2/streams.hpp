#pragma once

// DGLZ2 block header (v2) and the eight token streams.
//
// The v2 header keeps the 16-byte layout of v1 but bumps the version and
// extends the flag byte:
//
//   u8  version = 2
//   u8  flags      bit0 WINDOW_BLOCK, bit1 TABLE_PER_SEGMENT, bit2 LIT_CTX,
//                  bit3 REP, bit4 SPARSE_TABLES, others rejected
//   u16 reserved = 0
//   u32 uncompressed_size
//   u8  segment_shift  (16 => 64 KiB segments, 0 => a single segment)
//   u8  stream_mask    bit i set when stream i is present
//   u16 reserved2 = 0
//   u32 num_segments
//
// Tokens are distributed over eight streams. REP and SLOT are only allowed
// when the codec parameters enable them; SLOT is reserved for the MVP.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace digamma::codec::dglz2 {

inline constexpr std::size_t kHeaderSize = 16;
inline constexpr std::uint8_t kFormatVersion = 2;

inline constexpr std::uint8_t kHdrFlagWindowBlock = 1u << 0;
inline constexpr std::uint8_t kHdrFlagTablePerSegment = 1u << 1;
inline constexpr std::uint8_t kHdrFlagLitCtx = 1u << 2;
inline constexpr std::uint8_t kHdrFlagRep = 1u << 3;
// Every frequency table of the block uses the sparse layout (bitmap + present
// frequencies). Requires the SPARSE_TABLES codec parameter.
inline constexpr std::uint8_t kHdrFlagSparseTables = 1u << 4;
inline constexpr std::uint8_t kHdrKnownFlags =
    kHdrFlagWindowBlock | kHdrFlagTablePerSegment | kHdrFlagLitCtx | kHdrFlagRep | kHdrFlagSparseTables;

struct BlockHeader {
    std::uint8_t version = kFormatVersion;
    std::uint8_t flags = kHdrFlagWindowBlock;
    std::uint32_t uncompressed_size = 0;
    std::uint8_t segment_shift = 16;
    std::uint8_t stream_mask = 0;
    std::uint32_t num_segments = 1;
};

[[nodiscard]] std::vector<std::byte> encode_block_header(const BlockHeader& header);

// Returns nullopt for a short buffer, a bad version, unknown flag bits,
// non-zero reserved fields, an unsupported segment_shift or an inconsistent
// num_segments.
[[nodiscard]] std::optional<BlockHeader> decode_block_header(std::span<const std::byte> data) noexcept;

enum class StreamIndex : std::uint8_t {
    kLit = 0,  // literal bytes, context modelled
    kLl = 1,   // literal-run length
    kMl = 2,   // matchlen_code = match length - 3
    kD0 = 3,   // low byte of dcode = distance - 1 (new distances)
    kD1 = 4,   // middle byte of dcode
    kD2 = 5,   // high byte of dcode
    kRep = 6,  // 0..3 repeat rep[i], 4 new distance (then D0/D1/D2)
    kSlot = 7, // reserved for dist_mode != 0
};

inline constexpr std::size_t kStreamCount = 8;

[[nodiscard]] constexpr std::size_t to_index(StreamIndex index) noexcept {
    return static_cast<std::size_t>(index);
}

// Number of segments for a block. segment_shift == 0 means a single segment.
[[nodiscard]] std::uint32_t num_segments(std::uint32_t uncompressed_size, std::uint8_t segment_shift) noexcept;

// Segment that owns a position.
[[nodiscard]] std::uint32_t segment_of(std::uint32_t position, std::uint8_t segment_shift) noexcept;

// The eight token streams and their per-segment bookkeeping. Every token
// belongs entirely to the segment of its start position, so
// segment_sizes[stream][segment] is the number of raw bytes the stream
// contributes to that segment.
struct TokenStreams {
    std::array<std::vector<std::byte>, kStreamCount> data;
    std::array<std::vector<std::uint32_t>, kStreamCount> segment_sizes;

    [[nodiscard]] std::vector<std::byte>& stream(StreamIndex index) noexcept {
        return data[to_index(index)];
    }
    [[nodiscard]] const std::vector<std::byte>& stream(StreamIndex index) const noexcept {
        return data[to_index(index)];
    }
    [[nodiscard]] std::span<const std::byte> view(StreamIndex index) const noexcept {
        return data[to_index(index)];
    }
    [[nodiscard]] std::vector<std::uint32_t>& segments(StreamIndex index) noexcept {
        return segment_sizes[to_index(index)];
    }
    [[nodiscard]] const std::vector<std::uint32_t>& segments(StreamIndex index) const noexcept {
        return segment_sizes[to_index(index)];
    }

    void resize_segments(std::uint32_t count);
};

}  // namespace digamma::codec::dglz2
