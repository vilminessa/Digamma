#pragma once

// Frequency model: histogram normalisation, prefix sums and the decoder LUT.

#include <array>
#include <cstdint>
#include <vector>

#include "digamma/codec/rans/common.hpp"

namespace digamma::codec::rans {

// Sum of the frequencies (must equal the scale M for a usable table).
[[nodiscard]] std::uint32_t total(const std::array<std::uint16_t, kSymbols>& freq) noexcept;

// Normalises a 256-bin histogram so that the frequencies sum exactly to
// `scale`. Integer arithmetic only. `total` is the number of samples and must
// equal the sum of the histogram. Returns kInvalid for an empty histogram,
// scale 0 or an inconsistent total.
[[nodiscard]] Status normalize(const std::array<std::uint64_t, kSymbols>& histogram,
                               std::uint64_t total,
                               std::uint32_t scale,
                               std::array<std::uint16_t, kSymbols>& freq) noexcept;

// cum[s] = sum of freq[t] for t < s.
void build_cum(const std::array<std::uint16_t, kSymbols>& freq,
               std::array<std::uint16_t, kSymbols>& cum) noexcept;

// DecodeTable itself is public API (digamma/codec/rans/common.hpp); the LUT
// accessors below are the internal packing helpers.
[[nodiscard]] constexpr std::uint8_t lut_symbol(std::uint32_t entry) noexcept {
    return static_cast<std::uint8_t>(entry >> 24);
}

[[nodiscard]] constexpr std::uint32_t lut_freq(std::uint32_t entry,
                                              std::uint32_t scale_bits,
                                              std::uint32_t scale_mask) noexcept {
    return ((entry >> scale_bits) & scale_mask) + 1;
}

[[nodiscard]] constexpr std::uint32_t lut_cum(std::uint32_t entry,
                                             std::uint32_t scale_mask) noexcept {
    return entry & scale_mask;
}

// Builds the decoder LUT from a table whose frequencies sum to `scale`.
// Returns kInvalid when the scale is not a supported power of two, the sum or
// the prefix sums are inconsistent.
[[nodiscard]] Status build_lut(const FrequencyTable& table, std::uint32_t scale, DecodeTable& lut);

}  // namespace digamma::codec::rans
