#pragma once

// Shared types and constants of the DGLZ codec layer.
//
// DGLZ is the assembly of the LZ token layer and the rANS entropy layer: the
// six token streams of the LZ layer are entropy coded per segment with rANS
// and packed into one block payload. The normative description of the
// bitstream lives in docs/DGLZ.md.

#include <cstdint>

#include "digamma/codec/status.hpp"

namespace digamma::codec::dglz {

// Codec ids as registered in the .v6 codec table. The values match
// digamma::format::kCodecStore and digamma::format::kCodecDglz.
inline constexpr std::uint8_t kCodecStore = 0x00;
inline constexpr std::uint8_t kCodecDglz = 0x10;

// Default resource limit for one block: the container's 1 GiB
// (format::kMaxBlockUncompressed). A caller may tighten it, or raise it
// through Config::max_block_size.
//
// The effective ceiling is lower than the u32 limit of the LZ header: the
// seam addresses the token buffer with u32 offsets and the total raw symbols
// of a block are bounded by a small multiple of its size (3x for DGLZ, 4x for
// DGLZ2), so a block near 4 GiB is only decodable while that total stays
// below 2^32. The default of 1 GiB always fits.
inline constexpr std::uint32_t kMaxBlockSize = 1u << 30;

// The codec-wide error domain (digamma/codec/status.hpp).
using Status = codec::Status;
using codec::ok;

}  // namespace digamma::codec::dglz
