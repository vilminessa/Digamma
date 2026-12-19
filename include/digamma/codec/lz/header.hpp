#pragma once

// LZ payload header (v1).
//
//   u8  version = 1
//   u8  flags        bit0 WINDOW_BLOCK, bit1 TABLE_PER_SEGMENT, others rejected
//   u16 reserved = 0
//   u32 uncompressed_size
//   u8  segment_shift  (16 => 64 KiB segments, 0 => a single segment)
//   u8  stream_mask    bit i set when stream i is present
//   u16 reserved2 = 0
//   u32 num_segments
//
// The frequency tables and the rANS payload follow after these 16 bytes; they
// are part of the entropy layer and are not handled here.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "digamma/codec/lz/common.hpp"

namespace digamma::codec::lz {

inline constexpr std::size_t kLzHeaderSize = 16;
inline constexpr uint8_t kLzVersion = 1;
inline constexpr uint8_t kFlagWindowBlock = 1u << 0;
inline constexpr uint8_t kFlagTablePerSegment = 1u << 1;
inline constexpr uint8_t kKnownFlags = kFlagWindowBlock | kFlagTablePerSegment;
inline constexpr uint8_t kAllStreamsMask = 0x3F;

struct LzHeader {
    uint8_t version = kLzVersion;
    bool window_block = false;
    bool table_per_segment = false;
    uint32_t uncompressed_size = 0;
    uint8_t segment_shift = 16;
    uint8_t stream_mask = kAllStreamsMask;
    uint32_t num_segments = 1;

    [[nodiscard]] uint8_t flags() const noexcept;
};

// Serializes the fixed 16-byte header.
[[nodiscard]] std::vector<std::byte> encode_header(const LzHeader& header);

// Parses and validates a header. Returns nullopt for a short buffer, a bad
// version, unknown flag bits, non-zero reserved fields, an unsupported
// segment_shift, an out-of-range stream_mask or an inconsistent num_segments.
[[nodiscard]] std::optional<LzHeader> decode_header(std::span<const std::byte> data) noexcept;

}  // namespace digamma::codec::lz
