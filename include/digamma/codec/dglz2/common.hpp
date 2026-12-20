#pragma once

// Shared types and constants of the DGLZ2 codec layer.
//
// DGLZ2 is the second-generation assembly of the LZ token layer and the rANS
// entropy layer: eight token streams (the six of DGLZ v1 plus REP and the
// reserved SLOT), context-modelled literals and repeat distances. The
// normative description lives in docs/DGLZ2.md.

#include <cstdint>

namespace digamma::codec::dglz2 {

// Codec ids as registered in the .v6 codec table.
inline constexpr std::uint8_t kCodecStore = 0x00;
inline constexpr std::uint8_t kCodecDglz = 0x10;
inline constexpr std::uint8_t kCodecDglz2 = 0x11;

// Default resource limit for one block: the container's 1 GiB
// (format::kMaxBlockUncompressed). A caller may tighten it, or raise it up to
// the u32 limit of the block header, through Config::max_block_size.
inline constexpr std::uint32_t kMaxBlockSize = 1u << 30;

// Error status of every entry point. No exceptions cross the API boundary:
// errors inside the LZ/rANS layers are translated into these values and an
// allocation failure is reported as kOutOfMemory.
enum class Status : std::uint8_t {
    kOk = 0,
    kInvalid = 1,      // inconsistent parameters, header, table or size field
    kTruncated = 2,    // a read ran past the end of the payload
    kCorrupt = 3,      // the payload decodes but does not reconstruct the block
    kUnsupported = 4,  // unknown codec id, codec version, flag or parameter set
    kOutOfMemory = 5,  // an allocation failed
};

[[nodiscard]] constexpr bool ok(Status status) noexcept {
    return status == Status::kOk;
}

}  // namespace digamma::codec::dglz2
