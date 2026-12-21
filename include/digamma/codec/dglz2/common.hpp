#pragma once

// Shared types and constants of the DGLZ2 codec layer.
//
// DGLZ2 is the second-generation assembly of the LZ token layer and the rANS
// entropy layer: eight token streams (the six of DGLZ v1 plus REP and the
// reserved SLOT), context-modelled literals and repeat distances. The
// normative description lives in docs/DGLZ2.md.

#include <cstdint>

#include "digamma/codec/status.hpp"

namespace digamma::codec::dglz2 {

// Codec ids as registered in the .v6 codec table.
inline constexpr std::uint8_t kCodecStore = 0x00;
inline constexpr std::uint8_t kCodecDglz = 0x10;
inline constexpr std::uint8_t kCodecDglz2 = 0x11;

// Default resource limit for one block: the container's 1 GiB
// (format::kMaxBlockUncompressed). A caller may tighten it, or raise it up to
// the u32 limit of the block header, through Config::max_block_size.
inline constexpr std::uint32_t kMaxBlockSize = 1u << 30;

// The codec-wide error domain (digamma/codec/status.hpp).
using Status = codec::Status;
using codec::ok;

}  // namespace digamma::codec::dglz2
