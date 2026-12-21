#pragma once

// Precomputed encoder model for one FrequencyTable.
//
// The rANS encoder needs three things per symbol: the exact-division
// reciprocal, the renormalisation limit ((L >> scale_bits) << 8) * f, and the
// prefix sum. They depend only on the table and the parameters, so they are
// computed once when the model is built and reused by every frame coded with
// that table instead of being rebuilt per frame.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "digamma/codec/detail/rans/reciprocal.hpp"
#include "digamma/codec/rans/codec.hpp"
#include "digamma/codec/rans/common.hpp"

namespace digamma::codec::rans {

struct EncodeModel {
    std::array<Reciprocal, kSymbols> reciprocals{};
    std::array<std::uint64_t, kSymbols> limits{};  // renorm_base * freq
    std::array<std::uint16_t, kSymbols> cum{};
    std::uint32_t scale = 0;
    std::uint32_t lower_bound = 0;
};

// Validates the table against the parameters (sum == scale and cum is the
// prefix sum of freq) and precomputes the per-symbol data. Returns kInvalid
// for invalid parameters or an inconsistent table. This is the validation
// point of the encoder: callers that code several frames with one table build
// the model once and skip the per-frame table check.
[[nodiscard]] Status build_encode_model(const FrequencyTable& table, const CoderParams& params,
                                        EncodeModel& model) noexcept;

// Encoder core driven by an already built model. `symbols` must only use
// symbols with a non-zero frequency; a zero-frequency symbol is kInvalid.
// Produces exactly the same states and regions as encode().
[[nodiscard]] Status encode_with_model(std::span<const std::byte> symbols,
                                       const EncodeModel& model, std::uint32_t lanes,
                                       EncoderOutput& out);

}  // namespace digamma::codec::rans
