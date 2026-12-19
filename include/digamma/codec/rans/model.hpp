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
// `scale`. Integer arithmetic only. `total` is the number of samples
// (sum of the histogram). Returns kInvalid for an empty histogram or scale 0.
[[nodiscard]] Status normalize(const std::array<std::uint64_t, kSymbols>& histogram,
                               std::uint64_t total,
                               std::uint32_t scale,
                               std::array<std::uint16_t, kSymbols>& freq) noexcept;

// cum[s] = sum of freq[t] for t < s.
void build_cum(const std::array<std::uint16_t, kSymbols>& freq,
               std::array<std::uint16_t, kSymbols>& cum) noexcept;

// One decoded slot: the symbol plus the values needed to advance the state.
struct LutEntry {
    std::uint8_t symbol = 0;
    std::uint16_t freq = 0;
    std::uint16_t cum = 0;
};

// The decoding table is indexed by (state & (M - 1)) and has exactly M slots.
struct DecodeTable {
    std::vector<LutEntry> entries;
};

// Builds the decoder LUT from a table whose frequencies sum to `scale`.
// Returns kInvalid when the sum or the prefix sums are inconsistent.
[[nodiscard]] Status build_lut(const FrequencyTable& table, std::uint32_t scale, DecodeTable& lut);

}  // namespace digamma::codec::rans
