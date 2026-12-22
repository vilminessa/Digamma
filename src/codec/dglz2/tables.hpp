#pragma once

// Sparse/dense serialisation of DGLZ2 frequency tables.
//
// A dense table is the 256 frequencies of two bytes each (512 bytes). The
// sparse layout is:
//
//   u8 present[32]   symbol s is present when bit (s & 7) of present[s >> 3]
//   u16 freq[K]      K = popcount(present), ascending symbol, each >= 1
//
// K >= 1 and the frequencies sum to M = 4096. The canonical encoder form is
// sparse iff 32 + 2K < 512 (K <= 239); the decoder does not check the form -
// the block flag decides - and accepts any K, including 256.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/dglz2/common.hpp"
#include "digamma/codec/rans/common.hpp"

namespace digamma::codec::dglz2 {

inline constexpr std::size_t kSymbolBitmapBytes = rans::kSymbols / 8;  // 32
inline constexpr std::size_t kDenseTableBytes = rans::kSymbols * 2;    // 512

// Serialised size of one table in the requested form.
[[nodiscard]] std::size_t table_size(const rans::FrequencyTable& table, bool sparse) noexcept;

// Appends one table. `sparse` is the block-wide decision (all tables of a block
// share it); the canonical per-table rule is the caller's.
void append_table(const rans::FrequencyTable& table, bool sparse, std::vector<std::byte>& out);

// Reads one table at `cursor` and advances it. Only `freq` is filled (`cum` is
// left zero: call rans::build_cum). Returns kTruncated for a short buffer and
// kInvalid for K == 0, a present symbol with frequency 0, or a frequency sum
// other than M = 4096.
[[nodiscard]] Status read_table(std::span<const std::byte> data, std::size_t& cursor, bool sparse,
                                rans::FrequencyTable& out) noexcept;

}  // namespace digamma::codec::dglz2
