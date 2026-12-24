#pragma once

// DGLZ2 codec parameters (24 bytes).
//
// The parameters describe how DGLZ2 blocks are produced. They are stored in
// the container's codec table (format::CodecInfo::params inside the TOC); the
// registry entry of DGLZ2 marks them as required, so a DGLZ2 block is only
// decoded when the table carries them.
//
//   offset size field             v3 value / meaning
//   0      1    version           3      (2 is still accepted when decoding)
//   1      1    lanes             8      rANS interleaving factor (1..32)
//   2      1    rans_scale_bits   12     M = 4096
//   3      1    flags             bit0 LZ, bit1 REP, bit2 LIT_CTX,
//                                     bit3 SPARSE_TABLES
//   4      1    segment_shift     16     LZ segment size (16 => 64 KiB, 0 => one)
//   5      1    min_match         3      shortest match the decoder accepts
//   6      1    lit_ctx_bits      3      LIT context bits (0..3 in v2, 0..8 in v3)
//   7      1    rep_count         4      number of repeat distances (4 with REP)
//   8      4    substream_size    65536  nominal segment size
//   12     4    max_match         1048576 longest match the encoder emits
//   16     4    window            0      0 = no extra limit (distance is 24-bit)
//   20     1    parse_mode        0      informational: 0 fast, 1 lazy2
//   21     1    dist_mode         0      0 = byte distances (D0/D1/D2)
//   22     2    reserved          0
//
// All fields are little-endian.

#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <vector>

#include "digamma/codec/dglz2/common.hpp"
#include "digamma/codec/lz/common.hpp"
#include "digamma/codec/rans/common.hpp"

namespace digamma::codec::dglz2 {

inline constexpr std::size_t kCodecParamsSize = 24;
// Version 3 adds the SPARSE_TABLES flag and widens the lit_ctx_bits rule.
// Version 2 blocks stay readable: never compare against kCodecParamsVersion
// alone, use is_supported_params_version().
inline constexpr std::uint8_t kCodecParamsVersion = 3;
inline constexpr std::uint8_t kMinSupportedParamsVersion = 2;
inline constexpr std::uint8_t kMaxSupportedParamsVersion = 3;

[[nodiscard]] constexpr bool is_supported_params_version(std::uint8_t version) noexcept {
    return version >= kMinSupportedParamsVersion && version <= kMaxSupportedParamsVersion;
}

inline constexpr std::uint8_t kFlagLz = 1u << 0;
inline constexpr std::uint8_t kFlagRep = 1u << 1;
inline constexpr std::uint8_t kFlagLitCtx = 1u << 2;
inline constexpr std::uint8_t kFlagSparseTables = 1u << 3;
inline constexpr std::uint8_t kKnownFlags = kFlagLz | kFlagRep | kFlagLitCtx | kFlagSparseTables;

inline constexpr std::uint8_t kDefaultLanes = static_cast<std::uint8_t>(rans::kDefaultLanes);
inline constexpr std::uint8_t kDefaultRansScaleBits = static_cast<std::uint8_t>(rans::kScaleBits);
// The 64 KiB segmentation value: the only non-zero value the format allows.
// It is NOT the Config default (that one is 0, one segment per block); the
// name deliberately does not say "default".
inline constexpr std::uint8_t kSegmentedShift = 16;
inline constexpr std::uint32_t kDefaultSubstreamSize = lz::kSegmentSize;
inline constexpr std::uint8_t kMinMatch = static_cast<std::uint8_t>(lz::kMinMatch);
inline constexpr std::uint32_t kDefaultMaxMatch = lz::kMaxMatchEnc;
// The v2 payload rule for LIT context width: at most 3 bits. v3 widens the
// range to 8 (order-1 contexts), so this is a v2 limit, not a global maximum;
// valid() applies it only to v2 and params_of() uses it as the v3 threshold.
inline constexpr std::uint8_t kV2MaxLitCtxBits = 3;
inline constexpr std::uint8_t kRepCount = 4;

struct CodecParams {
    std::uint8_t version = kCodecParamsVersion;
    std::uint8_t lanes = kDefaultLanes;
    std::uint8_t rans_scale_bits = kDefaultRansScaleBits;
    // The defaults describe the default encoder: sparse tables are on now.
    std::uint8_t flags = kFlagLz | kFlagRep | kFlagLitCtx | kFlagSparseTables;
    std::uint8_t segment_shift = kSegmentedShift;
    std::uint8_t min_match = kMinMatch;
    std::uint8_t lit_ctx_bits = kV2MaxLitCtxBits;
    std::uint8_t rep_count = kRepCount;
    std::uint32_t substream_size = kDefaultSubstreamSize;
    std::uint32_t max_match = kDefaultMaxMatch;
    std::uint32_t window = 0;
    std::uint8_t parse_mode = 0;
    std::uint8_t dist_mode = 0;

    // Checks every field against the values DGLZ2 v2/v3 define. dist_mode != 0
    // is a valid field but an unsupported feature, so valid() accepts it and
    // decode_params() reports it as kUnsupported.
    [[nodiscard]] bool valid() const noexcept;
};

static_assert(sizeof(CodecParams) == kCodecParamsSize, "CodecParams mirrors the 24-byte on-disk block");
static_assert(std::is_trivially_copyable_v<CodecParams>);
static_assert(std::is_standard_layout_v<CodecParams>);

// Serialises the 24-byte parameter block into `out` without throwing:
// allocation failure is reported as kOutOfMemory.
[[nodiscard]] Status encode_params(const CodecParams& params, std::vector<std::byte>& out) noexcept;

// Legacy convenience wrapper; prefer the noexcept overload above. It returns a
// bare vector and can throw std::bad_alloc.
[[nodiscard]] std::vector<std::byte> encode_params(const CodecParams& params);

// Parses and validates a parameter block. Returns kTruncated for a short
// buffer, kUnsupported for an unknown version, flag bit or dist_mode, and
// kInvalid for any other inconsistency.
[[nodiscard]] Status decode_params(std::span<const std::byte> data, CodecParams& out) noexcept;

}  // namespace digamma::codec::dglz2
