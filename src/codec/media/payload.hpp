#pragma once

// Internal envelope of the media wrapper payload (docs/MEDIA.md §4).
//
// The payload is a versioned, self-describing table of entries followed by the
// stream bytes:
//
//   u8 version | u8 flags | varint entry_count
//   entry_count x { varint original_size, u8 recipe_id,
//                   bytes recipe_header (recipe-specific),
//                   u8 stream_count,
//                   stream_count x { varint raw_size, varint comp_size } }
//   stream bytes in entry order, then stream order
//
// parse_layout() validates the whole envelope (limits, sums, exact stream
// consumption) before any stream is decoded. Not part of the public API:
// include/digamma/codec/media/media.hpp is.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/media/media.hpp"

namespace digamma::codec::media::detail {

// Limits of payload version 1 (docs/MEDIA.md §8).
inline constexpr std::uint64_t kMaxEntries = 1024;
inline constexpr std::uint8_t kMaxStreamsPerEntry = 8;

// Recipe 0 ("DGLZ2"): one stream over the whole entry.
inline constexpr std::uint8_t kRecipeDglz2StreamCount = 1;
inline constexpr std::size_t kRecipeDglz2HeaderSize = 1;

// Recipe 0 stream_flags (the recipe header).
inline constexpr std::uint8_t kStreamStored = 1u << 0;
inline constexpr std::uint8_t kKnownStreamFlags = kStreamStored;

struct StreamRecord {
    std::uint64_t raw_size = 0;
    std::uint64_t comp_size = 0;
};

struct EntryRecord {
    std::uint64_t original_size = 0;
    std::uint8_t recipe_id = 0;
    std::uint8_t stream_flags = 0;
    std::uint8_t stream_count = 0;
    std::array<StreamRecord, kMaxStreamsPerEntry> streams{};
};

struct PayloadLayout {
    std::uint8_t version = 0;
    std::uint8_t flags = 0;
    std::vector<EntryRecord> entries;
    std::size_t data_offset = 0;  // first stream byte
    std::size_t data_size = 0;    // sum of comp_size; data_offset + data_size == payload size
};

// Parses and validates the envelope. Never allocates before entry_count has
// been checked against the remaining payload and the v1 limit.
//   kUnsupported unknown version, flag bit or recipe
//   kTruncated   payload ends inside a field or the stream data is short
//   kInvalid     malformed field (non-canonical varint, count/size out of range)
//   kCorrupt     violated invariant (raw/comp sums, trailing bytes)
[[nodiscard]] Status parse_layout(std::span<const std::byte> payload,
                                  std::uint32_t max_block_size, PayloadLayout& out) noexcept;

struct StreamInput {
    std::uint64_t raw_size = 0;
    std::span<const std::byte> bytes;
};

struct EntryInput {
    std::uint64_t original_size = 0;
    std::uint8_t recipe_id = kRecipeDglz2;
    std::uint8_t stream_flags = 0;
    std::span<const StreamInput> streams;
};

// Writes version 1 of the envelope. The caller is responsible for supplying a
// consistent entry model (compress() does); tests build invalid payloads by
// patching bytes.
[[nodiscard]] Status serialize_payload(std::span<const EntryInput> entries,
                                      std::vector<std::byte>& out) noexcept;

}  // namespace digamma::codec::media::detail
