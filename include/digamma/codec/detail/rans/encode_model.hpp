#pragma once

// Precomputed encoder model for one FrequencyTable.
//
// The rANS encoder needs three things per symbol: the exact-division
// reciprocal, the renormalisation limit ((L >> scale_bits) << 8) * f, and the
// prefix sum. They depend only on the table and the parameters, so they are
// computed once when the model is built and reused by every frame coded with
// that table instead of being rebuilt per frame.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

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

// One lane's output while the encoder walks the symbols backwards.
//
// The region starts at one byte per symbol and doubles on demand: a step
// emits a second byte only for a low-frequency symbol (scale_bits <= 12
// bounds a step at two bytes), so reserving the two-byte worst case up front
// would double the encoder's memory for the common case. Bytes are appended
// in reverse order; finish() trims the region and reverses it into coding
// order.
class LaneBuffer {
public:
    LaneBuffer() noexcept = default;

    explicit LaneBuffer(std::vector<std::byte>& region) noexcept : region_(&region) {
        cursor_ = region.data();
        end_ = region.empty() ? cursor_ : region.data() + region.size();
    }

    void put(std::byte value) {
        if (cursor_ == end_) {
            grow();
        }
        *cursor_++ = value;
    }

    // Number of bytes actually written.
    [[nodiscard]] std::size_t written() const noexcept {
        return region_ == nullptr || region_->empty()
                   ? 0
                   : static_cast<std::size_t>(cursor_ - region_->data());
    }

    void finish() {
        region_->resize(written());
        std::reverse(region_->begin(), region_->end());
    }

private:
    void grow() {
        const std::size_t used = written();
        region_->resize(region_->empty() ? 1 : region_->size() * 2);
        cursor_ = region_->data() + used;
        end_ = region_->data() + region_->size();
    }

    std::vector<std::byte>* region_ = nullptr;
    std::byte* cursor_ = nullptr;
    std::byte* end_ = nullptr;
};

// One rANS encoder step on one lane: renormalise (at most two bytes for
// scale_bits <= 12), then update the state with the exact division. Returns
// false for a zero-frequency symbol, before writing anything.
[[nodiscard]] inline bool encode_step(std::uint32_t& state, const EncodeModel& model,
                                     std::uint8_t symbol, LaneBuffer& out) {
    const std::uint64_t limit = model.limits[symbol];
    if (limit == 0) {
        return false;
    }
    if (static_cast<std::uint64_t>(state) >= limit) {
        out.put(static_cast<std::byte>(state & 0xFFu));
        state >>= 8;
        if (static_cast<std::uint64_t>(state) >= limit) {
            out.put(static_cast<std::byte>(state & 0xFFu));
            state >>= 8;
        }
    }
    const Division division = divide(state, model.reciprocals[symbol]);
    state = division.quotient * model.scale + division.remainder + model.cum[symbol];
    return true;
}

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
