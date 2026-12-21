#pragma once

// DGLZ codec parameters (24 bytes).
//
// The parameters describe how a DGLZ block was produced. They are stored in
// the container's codec table (format::CodecInfo::params inside the TOC), not
// inside the DGLZ block payload: the payload starts with the 16-byte LzHeader.
//
//   offset size field             v1 value / meaning
//   0      1    version           1
//   1      1    lanes             8      rANS interleaving factor (1..32)
//   2      1    rans_scale_bits   12     M = 4096
//   3      1    flags             1      bit0 LZ; other bits reserved = 0
//   4      1    segment_shift     16     LZ segment size (16 => 64 KiB, 0 => one)
//   5      1    min_match         3      shortest match the decoder accepts
//   6      2    reserved0         0
//   8      4    substream_size    65536  nominal segment size
//   12     4    max_match         1048576 longest match the encoder emits (1 MiB)
//   16     4    window            0      0 = no extra limit (distance is 24-bit)
//   20     4    reserved1         0
//
// All fields are little-endian.

#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <vector>

#include "digamma/codec/dglz/common.hpp"
#include "digamma/codec/lz/common.hpp"
#include "digamma/codec/rans/common.hpp"

namespace digamma::codec::dglz {

inline constexpr std::size_t kCodecParamsSize = 24;
inline constexpr std::uint8_t kCodecParamsVersion = 1;
inline constexpr std::uint8_t kFlagLz = 1u << 0;

inline constexpr std::uint8_t kDefaultLanes = static_cast<std::uint8_t>(rans::kDefaultLanes);
inline constexpr std::uint8_t kDefaultRansScaleBits = static_cast<std::uint8_t>(rans::kScaleBits);
inline constexpr std::uint8_t kDefaultSegmentShift = 16;
inline constexpr std::uint32_t kDefaultSubstreamSize = lz::kSegmentSize;
inline constexpr std::uint8_t kMinMatch = static_cast<std::uint8_t>(lz::kMinMatch);
inline constexpr std::uint32_t kDefaultMaxMatch = lz::kMaxMatchEnc;

struct CodecParams {
    std::uint8_t version = kCodecParamsVersion;
    std::uint8_t lanes = kDefaultLanes;
    std::uint8_t rans_scale_bits = kDefaultRansScaleBits;
    std::uint8_t flags = kFlagLz;
    std::uint8_t segment_shift = kDefaultSegmentShift;
    std::uint8_t min_match = kMinMatch;
    std::uint32_t substream_size = kDefaultSubstreamSize;
    std::uint32_t max_match = kDefaultMaxMatch;
    std::uint32_t window = 0;
    // On-disk bytes 20..23. Decode-only: decode_params() fills it (and rejects
    // a non-zero value); encode_params() rejects a non-zero value because it
    // is always zero in a block DGLZ produced.
    std::uint32_t reserved = 0;

    // Checks every field against the values DGLZ v1 defines.
    [[nodiscard]] bool valid() const noexcept;
};

static_assert(sizeof(CodecParams) == kCodecParamsSize, "CodecParams mirrors the 24-byte on-disk block");
static_assert(std::is_trivially_copyable_v<CodecParams>);
static_assert(std::is_standard_layout_v<CodecParams>);

// Serialises the 24-byte parameter block into `out` without throwing:
// allocation failure is reported as kOutOfMemory and a non-zero `reserved`
// field (which is decode-only) as kInvalid.
[[nodiscard]] Status encode_params(const CodecParams& params, std::vector<std::byte>& out) noexcept;

// Legacy convenience wrapper; prefer the noexcept overload above. It returns a
// bare vector and can throw std::bad_alloc, or std::invalid_argument when
// `reserved` is non-zero.
[[nodiscard]] std::vector<std::byte> encode_params(const CodecParams& params);

// Parses and validates a parameter block. Returns kTruncated for a short
// buffer, kUnsupported for an unknown version (checked first) and kInvalid
// for any other inconsistency (a buffer longer than 24 bytes, lanes, scale,
// flags, reserved fields, segment_shift).
[[nodiscard]] Status decode_params(std::span<const std::byte> data, CodecParams& out) noexcept;

}  // namespace digamma::codec::dglz
