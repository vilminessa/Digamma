#pragma once

// The six token streams of the LZ layer and their per-segment bookkeeping.
//
// A block is split into segments of 1 << segment_shift bytes (64 KiB by
// default). Every token belongs entirely to the segment of its start
// position, so the entropy layer can code each segment's streams separately.
// segment_sizes[stream][segment] is the number of raw (pre-entropy) bytes the
// stream contributes to that segment.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace digamma::codec::lz {

enum class StreamIndex : uint8_t {
    kLit = 0,  // literal bytes, in order
    kLl = 1,   // literal-run length k
    kMl = 2,   // matchlen_code = match length - 3
    kD0 = 3,   // low byte of dcode = distance - 1
    kD1 = 4,   // middle byte of dcode
    kD2 = 5,   // high byte of dcode
};

inline constexpr std::size_t kStreamCount = 6;

[[nodiscard]] constexpr std::size_t to_index(StreamIndex index) noexcept {
    return static_cast<std::size_t>(index);
}

// Number of segments for a block. segment_shift == 0 means a single segment.
[[nodiscard]] uint32_t num_segments(uint32_t uncompressed_size, uint8_t segment_shift) noexcept;

// Segment that owns a position.
[[nodiscard]] uint32_t segment_of(uint32_t position, uint8_t segment_shift) noexcept;

struct LzStreams {
    std::array<std::vector<std::byte>, kStreamCount> data;
    std::array<std::vector<uint32_t>, kStreamCount> segment_sizes;

    [[nodiscard]] std::vector<std::byte>& stream(StreamIndex index) noexcept {
        return data[to_index(index)];
    }
    [[nodiscard]] const std::vector<std::byte>& stream(StreamIndex index) const noexcept {
        return data[to_index(index)];
    }
    [[nodiscard]] std::span<const std::byte> view(StreamIndex index) const noexcept {
        return data[to_index(index)];
    }
    [[nodiscard]] std::vector<uint32_t>& segments(StreamIndex index) noexcept {
        return segment_sizes[to_index(index)];
    }
    [[nodiscard]] const std::vector<uint32_t>& segments(StreamIndex index) const noexcept {
        return segment_sizes[to_index(index)];
    }

    // Sizes every per-stream segment table to count entries.
    void resize_segments(uint32_t count);

    // Total number of raw bytes across all six streams.
    [[nodiscard]] std::size_t total_size() const noexcept;
};

}  // namespace digamma::codec::lz
