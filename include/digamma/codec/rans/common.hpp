#pragma once

// Shared types and constants of the rANS entropy layer.
//
// The codec is parameterised by the frequency scale M = 2^scale_bits and the
// lower bound L of the normalised state. The archive format pins them to the
// production values (M = 4096, L = 2^23); the tests use smaller values to
// check the arithmetic against hand-computed vectors.

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "digamma/codec/status.hpp"

namespace digamma::codec::rans {

inline constexpr std::size_t kSymbols = 256;

inline constexpr std::uint32_t kScaleBits = 12;
inline constexpr std::uint32_t kScale = std::uint32_t{1} << kScaleBits;  // M = 4096
inline constexpr std::uint32_t kLowerBoundBits = 23;
inline constexpr std::uint32_t kLowerBound = std::uint32_t{1} << kLowerBoundBits;  // L = 2^23

inline constexpr std::uint32_t kMaxLanes = 32;
inline constexpr std::uint32_t kDefaultLanes = 8;

// The codec-wide error domain (digamma/codec/status.hpp). The rANS layer
// reports kOk, kInvalid, kTruncated, kCorrupt and kOutOfMemory (an allocation
// failed); kUnsupported is not produced here.
using Status = codec::Status;
using codec::ok;

// Runtime codec parameters. The defaults are the production values.
struct CoderParams {
    std::uint32_t scale_bits = kScaleBits;
    std::uint32_t scale = kScale;
    std::uint32_t lower_bound = kLowerBound;

    // scale must be 1 << scale_bits, L must be a multiple of M and small
    // enough that the state always fits in 32 bits (x < 2^31).
    [[nodiscard]] constexpr bool valid() const noexcept {
        if (scale_bits == 0 || scale_bits >= 31) {
            return false;
        }
        if (scale != (std::uint32_t{1} << scale_bits)) {
            return false;
        }
        if (scale > kScale) {
            return false;
        }
        if (lower_bound < scale || lower_bound > kLowerBound) {
            return false;
        }
        return (lower_bound % scale) == 0;
    }
};

inline constexpr CoderParams kDefaultParams{};

// A complete frequency model for one block: the per-symbol frequencies and
// their prefix sums (cum[s] = sum of freq[t] for t < s).
struct FrequencyTable {
    std::array<std::uint16_t, kSymbols> freq{};
    std::array<std::uint16_t, kSymbols> cum{};
};

// The decoder table is indexed by (state & (M - 1)) and has exactly M slots.
// Every slot is packed into one u32: symbol << 24 | (freq - 1) << scale_bits
// | cum. freq - 1 keeps the degenerate freq = M = 4096 inside 12 bits, so the
// table is 16 KiB for the production scale. Packing needs 2 * scale_bits <= 24.
// It is part of the public rANS API because decode() takes it by reference.
struct DecodeTable {
    std::vector<std::uint32_t> entries;
};

}  // namespace digamma::codec::rans
