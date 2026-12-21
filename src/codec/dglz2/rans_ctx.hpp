#pragma once

// rANS variants of DGLZ2 with a per-symbol table selector, used for the
// context-modelled LIT stream. They reuse the rANS primitives (CoderParams, LUT,
// frame format) but keep the DGLZ2 context rule local, so the rANS v1 API is
// untouched.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/dglz2/common.hpp"
#include "digamma/codec/detail/rans/encode_model.hpp"
#include "digamma/codec/detail/rans/model.hpp"
#include "digamma/codec/rans/codec.hpp"
#include "digamma/codec/rans/common.hpp"

namespace digamma::codec::dglz2 {

inline constexpr std::size_t kMaxContexts = 1u << 3;  // lit_ctx_bits <= 3

// One frequency model per LIT context. presence bit c is set when context c
// has a table (i.e. it holds at least one symbol in the block).
struct LitModel {
    std::uint8_t ctx_bits = 0;
    std::uint8_t presence = 0;
    std::array<rans::FrequencyTable, kMaxContexts> tables{};
    std::array<rans::DecodeTable, kMaxContexts> luts{};
};

// Encodes one LIT segment. The context of symbol i is the high ctx_bits bits
// of symbol i-1 (0 for the first symbol of the segment). The encoder walks
// backwards and reads the previous byte from the input, so no state is needed.
// `encode_models` holds one precomputed encoder model per LIT context (only
// contexts present in `model` are used).
[[nodiscard]] Status encode_lit(std::span<const std::byte> symbols, const LitModel& model,
                               const std::array<rans::EncodeModel, kMaxContexts>& encode_models,
                               const rans::CoderParams& params, std::uint32_t lanes,
                               rans::EncoderOutput& out);

// Decodes one LIT segment. The context is taken from the previously decoded
// literal, reset to 0 at the segment start. A selected context without a
// table is kCorrupt.
[[nodiscard]] Status decode_lit(std::span<const std::uint32_t> state,
                               std::span<const std::uint32_t> lane_len,
                               std::span<const std::byte> payload, std::uint32_t raw_size,
                               std::size_t max_output, const LitModel& model,
                               const rans::CoderParams& params, std::uint32_t lanes,
                               std::vector<std::byte>& out);

}  // namespace digamma::codec::dglz2
