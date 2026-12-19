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

namespace digamma::codec::rans {

inline constexpr std::size_t kSymbols = 256;

inline constexpr std::uint32_t kScaleBits = 12;
inline constexpr std::uint32_t kScale = std::uint32_t{1} << kScaleBits;  // M = 4096
inline constexpr std::uint32_t kLowerBoundBits = 23;
inline constexpr std::uint32_t kLowerBound = std::uint32_t{1} << kLowerBoundBits;  // L = 2^23

inline constexpr std::uint32_t kMaxLanes = 32;
inline constexpr std::uint32_t kDefaultLanes = 8;

// Error status of every codec entry point. There are no exceptions; the
// values map to the format-level errors codec_invalid, codec_truncated and
// codec_corrupt.
enum class Status : std::uint8_t {
    kOk = 0,
    kInvalid = 1,    // inconsistent header, table or parameters
    kTruncated = 2,  // a read ran past the end of a region
    kCorrupt = 3,    // final state or byte position does not match
};

[[nodiscard]] constexpr bool ok(Status status) noexcept {
    return status == Status::kOk;
}

// Runtime codec parameters. The defaults are the production values.
struct Params {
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
        if (scale > 0xFFFFu) {
            return false;
        }
        if (lower_bound < scale || lower_bound > kLowerBound) {
            return false;
        }
        return (lower_bound % scale) == 0;
    }
};

inline constexpr Params kDefaultParams{};

// A complete frequency model for one block: the per-symbol frequencies and
// their prefix sums (cum[s] = sum of freq[t] for t < s).
struct FrequencyTable {
    std::array<std::uint16_t, kSymbols> freq{};
    std::array<std::uint16_t, kSymbols> cum{};
};

}  // namespace digamma::codec::rans
