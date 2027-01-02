#pragma once

// Shared types and constants of the DGLZ3 codec layer.
//
// DGLZ3 extends DGLZ2 with slot+extra distance coding. The normative
// description will live in docs/DGLZ3.md (TBD).

#include <cstdint>

#include "digamma/codec/status.hpp"

namespace digamma::codec::dglz3 {

// Codec id as registered in the .v6 codec table.
inline constexpr std::uint8_t kCodecDglz3 = 0x13;

// Default resource limit for one block: the container's 1 GiB
// (format::kMaxBlockUncompressed). A caller may tighten it through config.
inline constexpr std::uint32_t kMaxBlockSize = 1u << 30;

// The codec-wide error domain (digamma/codec/status.hpp).
using Status = codec::Status;
using codec::ok;

}  // namespace digamma::codec::dglz3
