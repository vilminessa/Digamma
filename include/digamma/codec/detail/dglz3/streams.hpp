#pragma once

// DGLZ3 block header (v3) and stream layout helpers.
//
// 24-byte layout (little-endian), analogous to DGLZ2 but extended:
//
//   offset size field
//   0      1    version = 3
//   1      1    flags
//   2      2    reserved0 = 0
//   4      4    uncompressed_size
//   8      1    segment_shift  (16 => 64 KiB segments, 0 => a single segment)
//   9      1    stream_mask    bit i set when stream i is present
//   10     2    reserved1 = 0
//   12     4    num_segments
//   16     4    dist_extra_size
//   20     4    reserved2 = 0

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace digamma::codec::dglz3 {

inline constexpr std::size_t kHeaderSize = 24;
inline constexpr std::uint8_t kFormatVersion = 3;

inline constexpr std::uint8_t kHdrFlagWindowBlock = 1u << 0;
inline constexpr std::uint8_t kHdrFlagTablePerSegment = 1u << 1;
inline constexpr std::uint8_t kHdrFlagLitCtx = 1u << 2;
inline constexpr std::uint8_t kHdrFlagRep = 1u << 3;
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
    std::uint32_t dist_extra_size = 0;
};

[[nodiscard]] std::vector<std::byte> encode_block_header(const BlockHeader& header);

// Returns nullopt for a short buffer, a bad version, unknown flag bits,
// non-zero reserved fields, an unsupported segment_shift or an inconsistent
// num_segments.
[[nodiscard]] std::optional<BlockHeader> decode_block_header(std::span<const std::byte> data) noexcept;

// Number of segments for a block. segment_shift == 0 means a single segment.
[[nodiscard]] std::uint32_t num_segments(std::uint32_t uncompressed_size, std::uint8_t segment_shift) noexcept;

// Segment that owns a position.
[[nodiscard]] std::uint32_t segment_of(std::uint32_t position, std::uint8_t segment_shift) noexcept;

}  // namespace digamma::codec::dglz3
