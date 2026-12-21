#include "digamma/codec/rans/codec.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <new>
#include <span>
#include <utility>
#include <vector>

#include "digamma/codec/detail/rans/encode_model.hpp"
#include "digamma/codec/detail/rans/model.hpp"
#include "digamma/codec/detail/rans/reciprocal.hpp"

// The decoder helpers are tiny but contain a loop, which MSVC's inliner
// refuses to inline on its own; the unrolled group is only fast when every
// step is inlined into it.
#if defined(_MSC_VER)
#define DIGAMMA_RANS_HOT __forceinline
#elif defined(__GNUC__) || defined(__clang__)
#define DIGAMMA_RANS_HOT inline __attribute__((always_inline))
#else
#define DIGAMMA_RANS_HOT inline
#endif

namespace digamma::codec::rans {
namespace {

[[nodiscard]] bool table_matches(const FrequencyTable& table, const CoderParams& params) {
    if (total(table.freq) != params.scale) {
        return false;
    }
    std::array<std::uint16_t, kSymbols> expected{};
    build_cum(table.freq, expected);
    return expected == table.cum;
}

// Everything the decoder inner loop needs, kept as scalars so the compiler can
// hold them in registers across the unrolled group.
struct DecoderContext {
    const std::uint32_t* lut;
    std::uint32_t scale_bits;
    std::uint32_t scale_mask;
    std::uint32_t lower_bound;
    const std::byte* payload;
};

// A byte the decoder never reads: it only backs the empty-payload case so the
// region pointers are never formed from a null pointer.
inline constexpr std::byte kUnusedByte{};

// Renormalises one lane with pointers. A well-formed frame needs at most two
// bytes here (scale_bits <= 12); the trailing loop only runs for hostile
// initial states below L, which the decoder deliberately accepts.
[[nodiscard]] DIGAMMA_RANS_HOT bool renorm_lane(std::uint32_t& x, const std::byte*& cursor,
                                              const std::byte* end,
                                              std::uint32_t lower_bound) noexcept {
    if (x < lower_bound) [[unlikely]] {
        if (cursor == end) {
            return false;
        }
        x = (x << 8) | std::to_integer<std::uint32_t>(*cursor++);
        if (x < lower_bound) [[unlikely]] {
            if (cursor == end) {
                return false;
            }
            x = (x << 8) | std::to_integer<std::uint32_t>(*cursor++);
            while (x < lower_bound) {
                if (cursor == end) {
                    return false;
                }
                x = (x << 8) | std::to_integer<std::uint32_t>(*cursor++);
            }
        }
    }
    return true;
}

// One rANS decoder step on one lane: symbol out, state update, renormalise.
[[nodiscard]] DIGAMMA_RANS_HOT bool decode_step(std::uint32_t& x, const DecoderContext& context,
                                              std::byte*& out, const std::byte*& cursor,
                                              const std::byte* end) noexcept {
    const std::uint32_t slot = x & context.scale_mask;
    const std::uint32_t entry = context.lut[slot];
    *out++ = static_cast<std::byte>(entry >> 24);
    x = (((entry >> context.scale_bits) & context.scale_mask) + 1) * (x >> context.scale_bits) +
        slot - (entry & context.scale_mask);
    return renorm_lane(x, cursor, end, context.lower_bound);
}

// One step on every lane, fully unrolled. The comma fold is evaluated left to
// right; & evaluates both operands, so a failing lane does not stall the
// independent lanes of the same group (the group still reports kTruncated as
// a whole, and every lane only reads its own region).
template <std::uint32_t Lanes, std::size_t... I>
[[nodiscard]] DIGAMMA_RANS_HOT bool decode_group(std::array<std::uint32_t, Lanes>& x,
                                                std::array<const std::byte*, Lanes>& cursor,
                                                std::array<const std::byte*, Lanes>& end,
                                                const DecoderContext& context, std::byte*& out,
                                                std::index_sequence<I...>) noexcept {
    bool ok = true;
    ((ok = ok & decode_step(x[I], context, out, cursor[I], end[I])), ...);
    return ok;
}

// Fixed lane count. For the default 8 lanes the body is a fully unrolled
// group loop with the states, cursors and region ends in registers; any other
// instantiation degenerates to the generic one-lane-at-a-time loop.
template <std::uint32_t Lanes>
[[nodiscard]] Status decode_lanes(const DecoderContext& context,
                                  std::span<const std::uint32_t> state,
                                  std::span<const std::uint32_t> lane_len,
                                  std::uint32_t raw_size,
                                  std::span<std::byte> out) noexcept {
    static_assert(Lanes > 0 && Lanes <= kMaxLanes);
    std::array<std::uint32_t, Lanes> x{};
    std::array<const std::byte*, Lanes> cursor{};
    std::array<const std::byte*, Lanes> end{};
    std::size_t running = 0;
    for (std::size_t lane = 0; lane < Lanes; ++lane) {
        x[lane] = state[lane];
        cursor[lane] = context.payload + running;
        running += lane_len[lane];
        end[lane] = context.payload + running;
    }

    std::byte* out_ptr = out.data();
    std::uint32_t index = 0;
    if constexpr (Lanes == kDefaultLanes) {
        for (; index + Lanes <= raw_size; index += Lanes) {
            if (!decode_group(x, cursor, end, context, out_ptr, std::make_index_sequence<Lanes>{})) {
                return Status::kTruncated;
            }
        }
    }

    // Tail, or the whole stream for a non-specialised lane count.
    std::uint32_t lane = 0;
    for (; index < raw_size; ++index) {
        if (!decode_step(x[lane], context, out_ptr, cursor[lane], end[lane])) {
            return Status::kTruncated;
        }
        if (++lane == Lanes) {
            lane = 0;
        }
    }

    for (std::size_t check = 0; check < Lanes; ++check) {
        if (x[check] != context.lower_bound) {
            return Status::kCorrupt;
        }
        if (cursor[check] != end[check]) {
            return Status::kCorrupt;
        }
    }
    return Status::kOk;
}

// Generic path for lane counts other than the default: the lane index is a
// runtime value and the per-lane data lives in small arrays.
[[nodiscard]] Status decode_runtime(const DecoderContext& context,
                                    std::span<const std::uint32_t> state,
                                    std::span<const std::uint32_t> lane_len,
                                    std::uint32_t raw_size,
                                    std::uint32_t lanes,
                                    std::span<std::byte> out) noexcept {
    std::array<std::uint32_t, kMaxLanes> x{};
    std::array<const std::byte*, kMaxLanes> cursor{};
    std::array<const std::byte*, kMaxLanes> end{};
    std::size_t running = 0;
    for (std::size_t lane = 0; lane < lanes; ++lane) {
        x[lane] = state[lane];
        cursor[lane] = context.payload + running;
        running += lane_len[lane];
        end[lane] = context.payload + running;
    }

    std::byte* out_ptr = out.data();
    std::size_t lane = 0;
    for (std::uint32_t index = 0; index < raw_size; ++index) {
        if (!decode_step(x[lane], context, out_ptr, cursor[lane], end[lane])) {
            return Status::kTruncated;
        }
        if (++lane == lanes) {
            lane = 0;
        }
    }

    for (std::size_t check = 0; check < lanes; ++check) {
        if (x[check] != context.lower_bound) {
            return Status::kCorrupt;
        }
        if (cursor[check] != end[check]) {
            return Status::kCorrupt;
        }
    }
    return Status::kOk;
}

#undef DIGAMMA_RANS_HOT

}  // namespace

Status encode(std::span<const std::byte> symbols,
              const FrequencyTable& table,
              const CoderParams& params,
              std::uint32_t lanes,
              EncoderOutput& out) {
    if (!params.valid()) {
        return Status::kInvalid;
    }
    if (lanes == 0 || lanes > kMaxLanes) {
        return Status::kInvalid;
    }
    EncodeModel model;
    const Status status = build_encode_model(table, params, model);
    if (status != Status::kOk) {
        return status;
    }
    return encode_with_model(symbols, model, lanes, out);
}

Status build_encode_model(const FrequencyTable& table, const CoderParams& params,
                          EncodeModel& model) noexcept {
    if (!params.valid()) {
        return Status::kInvalid;
    }
    if (!table_matches(table, params)) {
        return Status::kInvalid;
    }
    const std::uint64_t renorm_base =
        static_cast<std::uint64_t>(params.lower_bound >> params.scale_bits) << 8;
    model.scale = params.scale;
    model.lower_bound = params.lower_bound;
    model.cum = table.cum;
    for (std::size_t symbol = 0; symbol < kSymbols; ++symbol) {
        const std::uint32_t freq = table.freq[symbol];
        model.reciprocals[symbol] = freq == 0 ? Reciprocal{} : make_reciprocal(freq);
        model.limits[symbol] = renorm_base * freq;
    }
    return Status::kOk;
}

Status encode_with_model(std::span<const std::byte> symbols, const EncodeModel& model,
                         std::uint32_t lanes, EncoderOutput& out) {
    if (lanes == 0 || lanes > kMaxLanes) {
        return Status::kInvalid;
    }

    out.state.assign(lanes, model.lower_bound);
    out.regions.assign(lanes, {});

    // Worst case per lane is two renormalisation bytes per symbol
    // (docs/RANS.md §5.5: scale_bits <= 12), so the regions are reserved once
    // and written through raw pointers; they are trimmed at the end.
    const std::size_t count = symbols.size();
    std::array<std::byte*, kMaxLanes> cursor{};
    for (std::uint32_t index = 0; index < lanes; ++index) {
        const std::size_t lane_symbols = count / lanes + ((count % lanes) > index ? 1 : 0);
        out.regions[index].resize(lane_symbols * 2);
        cursor[index] = out.regions[index].data();
    }

    // Symbol i belongs to lane i mod N; walking backwards the lane counter
    // just decrements with wrap-around.
    std::size_t lane = symbols.empty() ? 0 : (symbols.size() - 1) % lanes;
    for (std::size_t index = symbols.size(); index-- > 0;) {
        const std::uint8_t symbol = std::to_integer<std::uint8_t>(symbols[index]);
        const std::uint64_t limit = model.limits[symbol];
        if (limit == 0) {
            return Status::kInvalid;  // zero frequency
        }

        std::uint32_t state = out.state[lane];
        if (static_cast<std::uint64_t>(state) >= limit) {
            *cursor[lane]++ = static_cast<std::byte>(state & 0xFFu);
            state >>= 8;
            if (static_cast<std::uint64_t>(state) >= limit) {
                *cursor[lane]++ = static_cast<std::byte>(state & 0xFFu);
                state >>= 8;
            }
        }
        const Division division = divide(state, model.reciprocals[symbol]);
        state = division.quotient * model.scale + division.remainder + model.cum[symbol];
        out.state[lane] = state;

        lane = lane == 0 ? lanes - 1 : lane - 1;
    }

    // Bytes were emitted last-to-first, so each region is reversed at the end.
    for (std::uint32_t index = 0; index < lanes; ++index) {
        std::vector<std::byte>& region = out.regions[index];
        // cursor is null only for a lane that never allocated (and got no
        // symbols); subtracting two null pointers would be undefined.
        const std::size_t written =
            cursor[index] == nullptr ? 0 : static_cast<std::size_t>(cursor[index] - region.data());
        region.resize(written);
        std::reverse(region.begin(), region.end());
    }
    return Status::kOk;
}

Status decode(std::span<const std::uint32_t> state,
              std::span<const std::uint32_t> lane_len,
              std::span<const std::byte> payload,
              std::uint32_t raw_size,
              std::size_t max_output,
              const DecodeTable& lut,
              const CoderParams& params,
              std::uint32_t lanes,
              std::vector<std::byte>& out) {
    if (raw_size == 0 || static_cast<std::size_t>(raw_size) > max_output) {
        return Status::kInvalid;
    }
    try {
        out.resize(raw_size);
    } catch (const std::bad_alloc&) {
        return Status::kOutOfMemory;
    }
    return decode_into(state, lane_len, payload, raw_size, max_output, lut, params, lanes, out);
}

Status decode_into(std::span<const std::uint32_t> state,
                   std::span<const std::uint32_t> lane_len,
                   std::span<const std::byte> payload,
                   std::uint32_t raw_size,
                   std::size_t max_output,
                   const DecodeTable& lut,
                   const CoderParams& params,
                   std::uint32_t lanes,
                   std::span<std::byte> out) noexcept {
    if (!params.valid()) {
        return Status::kInvalid;
    }
    if (lanes == 0 || lanes > kMaxLanes) {
        return Status::kInvalid;
    }
    if (state.size() != lanes || lane_len.size() != lanes) {
        return Status::kInvalid;
    }
    if (raw_size == 0 || static_cast<std::size_t>(raw_size) > max_output || out.size() != raw_size) {
        return Status::kInvalid;
    }
    if (lut.entries.size() != params.scale) {
        return Status::kInvalid;
    }

    std::uint64_t payload_total = 0;
    for (const std::uint32_t length : lane_len) {
        payload_total += length;
    }
    if (payload_total != payload.size()) {
        return Status::kInvalid;
    }

    // Initial states must be non-zero and leave room for a renormalisation
    // shift without overflowing the 32-bit state.
    const std::uint64_t state_limit = static_cast<std::uint64_t>(params.lower_bound) << 8;
    for (std::size_t lane = 0; lane < lanes; ++lane) {
        if (state[lane] == 0 || static_cast<std::uint64_t>(state[lane]) >= state_limit) {
            return Status::kInvalid;
        }
    }

    const std::byte* const payload_base = payload.empty() ? &kUnusedByte : payload.data();
    const DecoderContext context{lut.entries.data(), params.scale_bits, params.scale - 1,
                                 params.lower_bound, payload_base};
    if (lanes == kDefaultLanes) {
        return decode_lanes<kDefaultLanes>(context, state, lane_len, raw_size, out);
    }
    return decode_runtime(context, state, lane_len, raw_size, lanes, out);
}

Status decode(std::span<const std::uint32_t> state,
              std::span<const std::uint32_t> lane_len,
              std::span<const std::byte> payload,
              std::uint32_t raw_size,
              const DecodeTable& lut,
              const CoderParams& params,
              std::uint32_t lanes,
              std::vector<std::byte>& out) {
    return decode(state, lane_len, payload, raw_size, static_cast<std::size_t>(raw_size), lut,
                  params, lanes, out);
}

}  // namespace digamma::codec::rans
