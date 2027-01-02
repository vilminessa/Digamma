#pragma once

// DGLZ3 codec parameters (24 bytes).
//
// The parameters describe how DGLZ3 blocks are produced. They are stored in
// the container's codec table (format::CodecInfo::params inside the TOC); the
// registry entry of DGLZ3 marks them as required, so a DGLZ3 block is only
// decoded when the table carries them.
//
//   offset size field             v1 value / meaning
//   0      1    version           1
//   1      1    lanes             8      rANS interleaving factor (1..32)
//   2      1    rans_scale_bits   12     M = 4096
//   3      1    flags             bit0 LZ, bit1 REP, bit2 LIT_CTX,
//                                     bit3 SPARSE_TABLES, bit4 DIST_SLOT_CTX
//   4      1    segment_shift     16     LZ segment size (16 => 64 KiB, 0 => one)
//   5      1    min_match         3      shortest match the decoder accepts
//   6      1    lit_ctx_bits      3      LIT context bits (0..8)
//   7      1    rep_count         4      number of repeat distances (4 with REP)
//   8      4    substream_size    65536  nominal segment size
//   12     4    max_match         1048576 longest match the encoder emits
//   16     4    window            0      0 = no extra limit (distance is 24-bit)
//   20     1    parse_mode        0      informational: 0 fast, 1 lazy2
//   21     1    dist_mode         1      1 = slot+extra distances
//   22     2    reserved          0
//
// All fields are little-endian.

#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <vector>

#include "digamma/codec/dglz3/common.hpp"
#include "digamma/codec/lz/common.hpp"
#include "digamma/codec/rans/common.hpp"

namespace digamma::codec::dglz3 {

inline constexpr std::size_t kCodecParamsSize = 24;
inline constexpr std::uint8_t kCodecParamsVersion = 1;
inline constexpr std::uint8_t kMinSupportedParamsVersion = 1;
inline constexpr std::uint8_t kMaxSupportedParamsVersion = 1;

[[nodiscard]] constexpr bool is_supported_params_version(std::uint8_t version) noexcept {
    return version >= kMinSupportedParamsVersion && version <= kMaxSupportedParamsVersion;
}

inline constexpr std::uint8_t kFlagLz = 1u << 0;
inline constexpr std::uint8_t kFlagRep = 1u << 1;
inline constexpr std::uint8_t kFlagLitCtx = 1u << 2;
inline constexpr std::uint8_t kFlagSparseTables = 1u << 3;
inline constexpr std::uint8_t kFlagDistSlotCtx = 1u << 4;
inline constexpr std::uint8_t kKnownFlags =
    kFlagLz | kFlagRep | kFlagLitCtx | kFlagSparseTables | kFlagDistSlotCtx;

inline constexpr std::uint8_t kDefaultLanes = static_cast<std::uint8_t>(rans::kDefaultLanes);
inline constexpr std::uint8_t kDefaultRansScaleBits = static_cast<std::uint8_t>(rans::kScaleBits);
inline constexpr std::uint8_t kSegmentedShift = 16;
inline constexpr std::uint32_t kDefaultSubstreamSize = lz::kSegmentSize;
inline constexpr std::uint8_t kMinMatch = static_cast<std::uint8_t>(lz::kMinMatch);
inline constexpr std::uint32_t kDefaultMaxMatch = lz::kMaxMatchEnc;
inline constexpr std::uint8_t kDefaultLitCtxBits = 3;
inline constexpr std::uint8_t kRepCount = 4;
inline constexpr std::uint8_t kDistModeSlotExtra = 1;

struct CodecParams {
    std::uint8_t version = kCodecParamsVersion;
    std::uint8_t lanes = kDefaultLanes;
    std::uint8_t rans_scale_bits = kDefaultRansScaleBits;
    std::uint8_t flags = kFlagLz | kFlagRep | kFlagLitCtx | kFlagSparseTables;
    std::uint8_t segment_shift = kSegmentedShift;
    std::uint8_t min_match = kMinMatch;
    std::uint8_t lit_ctx_bits = kDefaultLitCtxBits;
    std::uint8_t rep_count = kRepCount;
    std::uint32_t substream_size = kDefaultSubstreamSize;
    std::uint32_t max_match = kDefaultMaxMatch;
    std::uint32_t window = 0;
    std::uint8_t parse_mode = 0;
    std::uint8_t dist_mode = kDistModeSlotExtra;

    // Checks every field against the values DGLZ3 v1 defines. A dist_mode
    // other than slot+extra is a valid field but an unsupported feature, so
    // valid() accepts it and decode_params() reports it as kUnsupported.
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

}  // namespace digamma::codec::dglz3
