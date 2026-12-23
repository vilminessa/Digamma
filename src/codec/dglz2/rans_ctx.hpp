#pragma once

// rANS variants of DGLZ2 with a per-symbol table selector, used for the
// context-modelled LIT stream. They reuse the rANS primitives (CoderParams, LUT,
// frame format) but keep the DGLZ2 context rule local, so the rANS v1 API is
// untouched.
//
// The context rule is the high lit_ctx_bits of the previous literal (0..8; 8 is
// the whole previous byte), the chain restarting at every LIT segment. For
// lit_ctx_bits >= 4 the decoder keeps a compact model (cum + coarse search
// table, 2.5 KiB per context) instead of the full 16 KiB decode LUT, and a
// context without a table escapes to context 0.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/dglz2/common.hpp"
#include "digamma/codec/detail/dglz2/lit_tables.hpp"
#include "digamma/codec/detail/rans/encode_model.hpp"
#include "digamma/codec/detail/rans/model.hpp"
#include "digamma/codec/rans/codec.hpp"
#include "digamma/codec/rans/common.hpp"

namespace digamma::codec::dglz2 {

inline constexpr std::size_t kMaxContexts = detail::kLitMaxContexts;  // lit_ctx_bits <= 8

// The LIT model of one block. presence bit c (bitmap, 32 bytes) is set when
// context c has a table; tables has 2^ctx_bits entries. The decoder fills
// either the full LUTs (ctx_bits <= 3, the v2 behaviour) or the compact
// cum+coarse model (ctx_bits >= 4).
struct LitModel {
    std::uint8_t ctx_bits = 0;
    std::array<std::uint8_t, detail::kLitPresenceBytes> presence{};
    std::vector<rans::FrequencyTable> tables;
    std::vector<rans::DecodeTable> luts;    // full LUT path (ctx_bits <= 3)
    std::vector<std::uint16_t> cum;         // compact path: 256 entries per context
    std::vector<std::uint16_t> coarse;      // compact path: 1024 entries per context

    [[nodiscard]] bool has_table(std::size_t context) const noexcept {
        return detail::lit_present(presence.data(), context) != 0;
    }
};

// Encodes one LIT segment. The context of symbol i is the high ctx_bits bits
// of symbol i-1 (0 for the first symbol of the segment). The encoder walks
// backwards and reads the previous byte from the input, so no state is needed.
// `encode_models` holds one precomputed encoder model per LIT context (only
// contexts present in `model` are used).
[[nodiscard]] Status encode_lit(std::span<const std::byte> symbols, const LitModel& model,
                               const std::vector<rans::EncodeModel>& encode_models,
                               const rans::CoderParams& params, std::uint32_t lanes,
                               rans::EncoderOutput& out);

// Decodes one LIT segment. The context is taken from the previously decoded
// literal, reset to 0 at the segment start.
//   ctx_bits <= 3: a selected context without a table is kCorrupt (v2 rule).
//   ctx_bits >= 4: a selected context without a table escapes to context 0;
//                  a missing context 0 is kCorrupt.
[[nodiscard]] Status decode_lit(std::span<const std::uint32_t> state,
                               std::span<const std::uint32_t> lane_len,
                               std::span<const std::byte> payload, std::uint32_t raw_size,
                               std::size_t max_output, const LitModel& model,
                               const rans::CoderParams& params, std::uint32_t lanes,
                               std::vector<std::byte>& out);

}  // namespace digamma::codec::dglz2
