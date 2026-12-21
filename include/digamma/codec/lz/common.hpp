#pragma once

// Public constants of the LZ layer (format v1).
//
// The LZ machinery itself (match finder, parser, encoder, decoder, streams,
// header and the varint helpers) lives in digamma/codec/detail/lz/: it is not
// part of the public codec API.

#include <cstdint>

namespace digamma::codec::lz {

// Format constants (v1).
inline constexpr std::uint32_t kBlockSize = 1u << 22;    // 4 MiB default block
inline constexpr std::uint32_t kSegmentSize = 1u << 16;  // 64 KiB segment
inline constexpr std::uint32_t kMinMatch = 3;            // shortest match the decoder accepts
inline constexpr std::uint32_t kMinMatchEnc = 4;         // shortest match the encoder emits
inline constexpr std::uint32_t kMaxMatchEnc = 1u << 20;  // 1 MiB longest encoded match
inline constexpr std::uint32_t kMaxWindow = 1u << 24;    // 16 MiB, fits a 24-bit distance
inline constexpr std::uint32_t kHashMul = 0x9E3779B1u;   // multiplicative hash constant
inline constexpr std::uint32_t kNil = 0xFFFFFFFFu;       // empty hash-chain link

}  // namespace digamma::codec::lz
