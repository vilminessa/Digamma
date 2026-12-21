#include "rans_ctx.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <new>
#include <span>
#include <utility>

namespace digamma::codec::dglz2 {
namespace {

// Same reasoning as src/codec/rans/codec.cpp: MSVC refuses to inline the tiny
// loop-carrying helpers into the unrolled group on its own, and the unrolled
// group is only fast when every step is inlined into it.
#if defined(_MSC_VER)
#define DIGAMMA_LIT_HOT __forceinline
#elif defined(__GNUC__) || defined(__clang__)
#define DIGAMMA_LIT_HOT inline __attribute__((always_inline))
#else
#define DIGAMMA_LIT_HOT inline
#endif

// A byte the decoder never reads: it only backs the empty-payload case so the
// region pointers are never formed from a null pointer.
constexpr std::byte kUnusedByte{};

[[nodiscard]] std::uint8_t context_of(std::uint8_t previous, std::uint8_t ctx_bits) noexcept {
    if (ctx_bits == 0) {
        return 0;
    }
    return static_cast<std::uint8_t>(previous >> (8 - ctx_bits));
}

[[nodiscard]] std::uint8_t symbol_at(std::span<const std::byte> symbols,
                                    std::size_t index) noexcept {
    return std::to_integer<std::uint8_t>(symbols[index]);
}

// Per-context invariants of one LIT frame, hoisted out of the symbol loop.
// `error[c]` keeps the decoder's per-symbol check order: 1 (no table, the
// presence bit is clear) is kCorrupt and is reported before 2 (table size is
// not the scale), which is kInvalid.
struct LitContexts {
    const std::uint32_t* lut[kMaxContexts]{};
    std::uint8_t error[kMaxContexts]{};
    const std::byte* payload = nullptr;
    std::uint32_t scale_bits = 0;
    std::uint32_t scale_mask = 0;
    std::uint32_t lower_bound = 0;
};

[[nodiscard]] LitContexts make_contexts(const LitModel& model, const rans::CoderParams& params,
                                       const std::byte* payload) noexcept {
    LitContexts contexts;
    for (std::size_t context = 0; context < kMaxContexts; ++context) {
        if ((model.presence & static_cast<std::uint8_t>(1u << context)) == 0) {
            contexts.error[context] = 1;
            continue;
        }
        contexts.lut[context] = model.luts[context].entries.data();
        if (model.luts[context].entries.size() != params.scale) {
            contexts.error[context] = 2;
        }
    }
    contexts.payload = payload;
    contexts.scale_bits = params.scale_bits;
    contexts.scale_mask = params.scale - 1;
    contexts.lower_bound = params.lower_bound;
    return contexts;
}

// Renormalises one lane with pointers. A well-formed frame needs at most two
// bytes here (scale_bits <= 12); the trailing loop only runs for hostile
// initial states below L, which the decoder deliberately accepts.
[[nodiscard]] DIGAMMA_LIT_HOT bool renorm_lit(std::uint32_t& x, const std::byte*& cursor,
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

// One LIT decoder step with an already selected context: symbol out, state
// update, renormalise.
[[nodiscard]] DIGAMMA_LIT_HOT Status lit_step_context(std::uint32_t& x, std::uint32_t context,
                                                     const LitContexts& contexts,
                                                     std::byte*& out, const std::byte*& cursor,
                                                     const std::byte* end,
                                                     std::uint8_t& previous) noexcept {
    const std::uint8_t error = contexts.error[context];
    if (error != 0) [[unlikely]] {
        return error == 1 ? Status::kCorrupt : Status::kInvalid;
    }
    const std::uint32_t slot = x & contexts.scale_mask;
    const std::uint32_t entry = contexts.lut[context][slot];
    const std::uint8_t symbol = rans::lut_symbol(entry);
    *out++ = static_cast<std::byte>(symbol);
    x = rans::lut_freq(entry, contexts.scale_bits, contexts.scale_mask) *
            (x >> contexts.scale_bits) +
        slot - rans::lut_cum(entry, contexts.scale_mask);
    previous = symbol;
    return renorm_lit(x, cursor, end, contexts.lower_bound) ? Status::kOk : Status::kTruncated;
}

// The same step with the context width known at compile time (CtxBits 0..3):
// the context is one constant shift of the previous literal.
template <std::uint32_t CtxBits>
[[nodiscard]] DIGAMMA_LIT_HOT Status lit_step(std::uint32_t& x, const LitContexts& contexts,
                                             std::byte*& out, const std::byte*& cursor,
                                             const std::byte* end,
                                             std::uint8_t& previous) noexcept {
    std::uint32_t context = 0;
    if constexpr (CtxBits != 0) {
        context = static_cast<std::uint32_t>(previous >> (8 - CtxBits));
    }
    return lit_step_context(x, context, contexts, out, cursor, end, previous);
}

// One step for every lane of a full group, fully unrolled. The comma fold is
// evaluated left to right and stops touching lanes after the first error, so
// the reported status is the one the sequential loop would have produced.
template <std::uint32_t CtxBits, std::size_t... I>
[[nodiscard]] DIGAMMA_LIT_HOT Status lit_group(
    std::array<std::uint32_t, rans::kDefaultLanes>& x,
    std::array<const std::byte*, rans::kDefaultLanes>& cursor,
    std::array<const std::byte*, rans::kDefaultLanes>& end, const LitContexts& contexts,
    std::byte*& out, std::uint8_t& previous, std::index_sequence<I...>) noexcept {
    Status status = Status::kOk;
    ((status = status == Status::kOk
                   ? lit_step<CtxBits>(x[I], contexts, out, cursor[I], end[I], previous)
                   : status),
     ...);
    return status;
}

// Default lane count with a compile-time context width: the states, cursors and
// region ends stay in registers across a fully unrolled group.
template <std::uint32_t CtxBits>
[[nodiscard]] Status decode_lit_fast(const LitContexts& contexts,
                                    std::span<const std::uint32_t> state,
                                    std::span<const std::uint32_t> lane_len,
                                    std::uint32_t raw_size,
                                    std::span<std::byte> out) noexcept {
    constexpr std::uint32_t kLanes = rans::kDefaultLanes;
    std::array<std::uint32_t, kLanes> x{};
    std::array<const std::byte*, kLanes> cursor{};
    std::array<const std::byte*, kLanes> end{};
    const std::byte* position = contexts.payload;
    for (std::size_t lane = 0; lane < kLanes; ++lane) {
        x[lane] = state[lane];
        cursor[lane] = position;
        position += lane_len[lane];
        end[lane] = position;
    }

    std::byte* out_ptr = out.data();
    std::uint8_t previous = 0;
    std::uint32_t index = 0;
    for (; index + kLanes <= raw_size; index += kLanes) {
        const Status status = lit_group<CtxBits>(x, cursor, end, contexts, out_ptr, previous,
                                                std::make_index_sequence<kLanes>{});
        if (status != Status::kOk) {
            return status;
        }
    }

    // Tail: the lane index continues at 0, because the group loop always ends
    // on a multiple of the lane count.
    std::uint32_t lane = 0;
    for (; index < raw_size; ++index) {
        const Status status =
            lit_step<CtxBits>(x[lane], contexts, out_ptr, cursor[lane], end[lane], previous);
        if (status != Status::kOk) {
            return status;
        }
        if (++lane == kLanes) {
            lane = 0;
        }
    }

    for (std::size_t check = 0; check < kLanes; ++check) {
        if (x[check] != contexts.lower_bound || cursor[check] != end[check]) {
            return Status::kCorrupt;
        }
    }
    return Status::kOk;
}

// Generic path: any lane count and the model's context width at run time.
[[nodiscard]] Status decode_lit_generic(const LitContexts& contexts, std::uint8_t ctx_bits,
                                       std::span<const std::uint32_t> state,
                                       std::span<const std::uint32_t> lane_len,
                                       std::uint32_t raw_size, std::uint32_t lanes,
                                       std::span<std::byte> out) noexcept {
    std::array<std::uint32_t, rans::kMaxLanes> x{};
    std::array<const std::byte*, rans::kMaxLanes> cursor{};
    std::array<const std::byte*, rans::kMaxLanes> end{};
    const std::byte* position = contexts.payload;
    for (std::size_t lane = 0; lane < lanes; ++lane) {
        x[lane] = state[lane];
        cursor[lane] = position;
        position += lane_len[lane];
        end[lane] = position;
    }

    std::byte* out_ptr = out.data();
    std::uint8_t previous = 0;
    std::size_t lane = 0;
    for (std::uint32_t index = 0; index < raw_size; ++index) {
        const std::uint32_t context = context_of(previous, ctx_bits);
        const Status status =
            lit_step_context(x[lane], context, contexts, out_ptr, cursor[lane], end[lane], previous);
        if (status != Status::kOk) {
            return status;
        }
        if (++lane == lanes) {
            lane = 0;
        }
    }

    for (std::size_t check = 0; check < lanes; ++check) {
        if (x[check] != contexts.lower_bound || cursor[check] != end[check]) {
            return Status::kCorrupt;
        }
    }
    return Status::kOk;
}

// One LIT encoder step: the context is the high bits of the previous input
// byte, so a round can read it from the span without any decoded state.
[[nodiscard]] DIGAMMA_LIT_HOT bool encode_lit_step(
    std::uint32_t& state, rans::LaneBuffer& buffer, const LitModel& model,
    const std::array<rans::EncodeModel, kMaxContexts>& encode_models,
    std::span<const std::byte> symbols, std::size_t index) {
    const std::uint8_t symbol = symbol_at(symbols, index);
    const std::uint8_t context =
        index == 0 ? std::uint8_t{0} : context_of(symbol_at(symbols, index - 1), model.ctx_bits);
    if ((model.presence & static_cast<std::uint8_t>(1u << context)) == 0) {
        return false;
    }
    return rans::encode_step(state, encode_models[context], symbol, buffer);
}

// One full round of lanes for the LIT encoder, fully unrolled: the round
// starts on lane Lanes-1, so the I-th symbol (index-1-I) is on lane Lanes-1-I.
template <std::uint32_t Lanes, std::size_t Capacity, std::size_t... I>
[[nodiscard]] DIGAMMA_LIT_HOT bool encode_lit_round(
    std::array<std::uint32_t, Capacity>& x, std::array<rans::LaneBuffer, Capacity>& buffers,
    const LitModel& model, const std::array<rans::EncodeModel, kMaxContexts>& encode_models,
    std::span<const std::byte> symbols, std::size_t index, std::index_sequence<I...>) {
    static_assert(Capacity >= Lanes);
    bool ok = true;
    ((ok = ok & encode_lit_step(x[Lanes - 1 - I], buffers[Lanes - 1 - I], model, encode_models,
                                symbols, index - 1 - I)),
     ...);
    return ok;
}

#undef DIGAMMA_LIT_HOT

}  // namespace

Status encode_lit(std::span<const std::byte> symbols, const LitModel& model,
                  const std::array<rans::EncodeModel, kMaxContexts>& encode_models,
                  const rans::CoderParams& params, std::uint32_t lanes, rans::EncoderOutput& out) {
    if (!params.valid()) {
        return Status::kInvalid;
    }
    if (lanes == 0 || lanes > rans::kMaxLanes) {
        return Status::kInvalid;
    }

    out.state.assign(lanes, params.lower_bound);
    out.regions.assign(lanes, {});

    // One byte per symbol per lane; the second renormalisation byte of a
    // low-frequency symbol grows the region on demand (LaneBuffer).
    const std::size_t count = symbols.size();
    std::array<rans::LaneBuffer, rans::kMaxLanes> buffers{};
    for (std::uint32_t index = 0; index < lanes; ++index) {
        const std::size_t lane_symbols = count / lanes + ((count % lanes) > index ? 1 : 0);
        out.regions[index].resize(lane_symbols);
        buffers[index] = rans::LaneBuffer(out.regions[index]);
    }

    // Local states: the unrolled round below keeps them in registers instead
    // of reloading them from the output vector on every step.
    std::array<std::uint32_t, rans::kMaxLanes> x{};
    for (std::uint32_t index = 0; index < lanes; ++index) {
        x[index] = params.lower_bound;
    }

    if (count != 0) {
        std::size_t index = count;
        std::size_t lane = (count - 1) % lanes;
        if (lanes == rans::kDefaultLanes) {
            // Finish the partial round first: every unrolled round then
            // starts on lane kDefaultLanes-1 and covers a whole cycle.
            std::size_t tail = (lane + 1) % rans::kDefaultLanes;
            for (; tail > 0; --tail) {
                --index;
                if (!encode_lit_step(x[lane], buffers[lane], model, encode_models, symbols,
                                     index)) {
                    return Status::kInvalid;
                }
                lane = lane == 0 ? lanes - 1 : lane - 1;
            }
            while (index >= rans::kDefaultLanes) {
                if (!encode_lit_round<rans::kDefaultLanes>(
                        x, buffers, model, encode_models, symbols, index,
                        std::make_index_sequence<rans::kDefaultLanes>{})) {
                    return Status::kInvalid;
                }
                index -= rans::kDefaultLanes;
            }
        }
        // Tail, or the whole stream for a non-specialised lane count.
        while (index > 0) {
            --index;
            if (!encode_lit_step(x[lane], buffers[lane], model, encode_models, symbols, index)) {
                return Status::kInvalid;
            }
            lane = lane == 0 ? lanes - 1 : lane - 1;
        }
    }

    for (std::uint32_t index = 0; index < lanes; ++index) {
        buffers[index].finish();
        out.state[index] = x[index];
    }
    return Status::kOk;
}

Status decode_lit(std::span<const std::uint32_t> state, std::span<const std::uint32_t> lane_len,
                  std::span<const std::byte> payload, std::uint32_t raw_size, std::size_t max_output,
                  const LitModel& model, const rans::CoderParams& params, std::uint32_t lanes,
                  std::vector<std::byte>& out) {
    if (!params.valid()) {
        return Status::kInvalid;
    }
    if (lanes == 0 || lanes > rans::kMaxLanes) {
        return Status::kInvalid;
    }
    if (state.size() != lanes || lane_len.size() != lanes) {
        return Status::kInvalid;
    }
    if (raw_size == 0 || static_cast<std::size_t>(raw_size) > max_output) {
        return Status::kInvalid;
    }
    if (model.ctx_bits > 3) {
        return Status::kInvalid;  // LitModel has at most 2^3 contexts
    }

    std::uint64_t payload_total = 0;
    for (const std::uint32_t length : lane_len) {
        payload_total += length;
    }
    if (payload_total != payload.size()) {
        return Status::kInvalid;
    }

    const std::uint64_t state_limit = static_cast<std::uint64_t>(params.lower_bound) << 8;
    for (std::size_t lane = 0; lane < lanes; ++lane) {
        if (state[lane] == 0 || static_cast<std::uint64_t>(state[lane]) >= state_limit) {
            return Status::kInvalid;
        }
    }

    try {
        out.resize(raw_size);
    } catch (const std::bad_alloc&) {
        return Status::kOutOfMemory;
    }

    const std::byte* const payload_base = payload.empty() ? &kUnusedByte : payload.data();
    const LitContexts contexts = make_contexts(model, params, payload_base);
    const std::span<std::byte> output(out);

    if (lanes == rans::kDefaultLanes) {
        switch (model.ctx_bits) {
            case 0:
                return decode_lit_fast<0>(contexts, state, lane_len, raw_size, output);
            case 1:
                return decode_lit_fast<1>(contexts, state, lane_len, raw_size, output);
            case 2:
                return decode_lit_fast<2>(contexts, state, lane_len, raw_size, output);
            case 3:
                return decode_lit_fast<3>(contexts, state, lane_len, raw_size, output);
            default:
                break;
        }
    }
    return decode_lit_generic(contexts, model.ctx_bits, state, lane_len, raw_size, lanes, output);
}

}  // namespace digamma::codec::dglz2
