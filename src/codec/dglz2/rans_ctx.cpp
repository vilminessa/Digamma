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
// not the scale), which is kInvalid. The full-LUT pointers (ctx_bits <= 3) and
// the compact cum+coarse pointers (ctx_bits >= 4) are never both used.
struct LitContexts {
    const std::uint32_t* lut[kMaxContexts]{};
    const std::uint16_t* cum[kMaxContexts]{};
    const std::uint16_t* coarse[kMaxContexts]{};
    std::uint8_t error[kMaxContexts]{};
    const std::byte* payload = nullptr;
    std::uint32_t scale = 0;
    std::uint32_t scale_bits = 0;
    std::uint32_t scale_mask = 0;
    std::uint32_t lower_bound = 0;
    bool compact = false;
    bool fallback = false;  // order-1: a missing context escapes to context 0
};

[[nodiscard]] LitContexts make_contexts(const LitModel& model, const rans::CoderParams& params,
                                       const std::byte* payload, bool compact,
                                       bool fallback) noexcept {
    LitContexts contexts;
    const std::size_t context_count = std::size_t{1} << model.ctx_bits;
    for (std::size_t context = 0; context < context_count; ++context) {
        if (!model.has_table(context)) {
            contexts.error[context] = 1;
            continue;
        }
        if (compact) {
            contexts.cum[context] = model.cum.data() + context * detail::kLitSymbols;
            contexts.coarse[context] = model.coarse.data() + context * detail::kLitCoarseBuckets;
        } else {
            contexts.lut[context] = model.luts[context].entries.data();
            if (model.luts[context].entries.size() != params.scale) {
                contexts.error[context] = 2;
            }
        }
    }
    contexts.payload = payload;
    contexts.scale = params.scale;
    contexts.scale_bits = params.scale_bits;
    contexts.scale_mask = params.scale - 1;
    contexts.lower_bound = params.lower_bound;
    contexts.compact = compact;
    contexts.fallback = fallback;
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
    std::uint8_t error = contexts.error[context];
    if (error != 0) [[unlikely]] {
        if (contexts.fallback && context != 0) {
            context = 0;  // PPM escape to the order-0 table
            error = contexts.error[0];
        }
        if (error != 0) {
            return error == 1 ? Status::kCorrupt : Status::kInvalid;
        }
    }
    const std::uint32_t slot = x & contexts.scale_mask;
    std::uint32_t symbol = 0;
    std::uint32_t frequency = 0;
    std::uint32_t cumulative = 0;
    if (contexts.compact) {
        const std::uint16_t* const cum = contexts.cum[context];
        symbol = detail::lit_symbol(contexts.coarse[context], cum, slot);
        cumulative = cum[symbol];
        const std::uint32_t next =
            symbol + 1 < detail::kLitSymbols ? cum[symbol + 1] : contexts.scale;
        frequency = next - cumulative;
    } else {
        const std::uint32_t entry = contexts.lut[context][slot];
        symbol = rans::lut_symbol(entry);
        frequency = rans::lut_freq(entry, contexts.scale_bits, contexts.scale_mask);
        cumulative = rans::lut_cum(entry, contexts.scale_mask);
    }
    *out++ = static_cast<std::byte>(symbol);
    x = frequency * (x >> contexts.scale_bits) + slot - cumulative;
    previous = static_cast<std::uint8_t>(symbol);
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
    // raw_size - index cannot overflow (index <= raw_size is the loop
    // invariant); index + kLanes could wrap near 2^32.
    for (; raw_size - index >= kLanes; index += kLanes) {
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

#undef DIGAMMA_LIT_HOT

}  // namespace

Status encode_lit(std::span<const std::byte> symbols, const LitModel& model,
                  const std::vector<rans::EncodeModel>& encode_models,
                  const rans::CoderParams& params, std::uint32_t lanes, rans::EncoderOutput& out) {
    if (!params.valid()) {
        return Status::kInvalid;
    }
    if (lanes == 0 || lanes > rans::kMaxLanes) {
        return Status::kInvalid;
    }
    if (model.ctx_bits > 8) {
        return Status::kInvalid;  // LitModel has at most 2^8 contexts
    }
    if (encode_models.size() < (std::size_t{1} << model.ctx_bits)) {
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

    if (count != 0) {
        std::size_t lane = (count - 1) % lanes;
        for (std::size_t index = count; index-- > 0;) {
            const std::uint8_t symbol = symbol_at(symbols, index);
            const std::uint8_t context = index == 0
                                             ? std::uint8_t{0}
                                             : context_of(symbol_at(symbols, index - 1), model.ctx_bits);
            std::size_t selected = context;
            if (!model.has_table(selected)) {
                // Same escape rule as the decoder: order-1 falls back to 0.
                if (model.ctx_bits >= 4 && model.has_table(0)) {
                    selected = 0;
                } else {
                    return Status::kInvalid;
                }
            }
            if (!rans::encode_step(out.state[lane], encode_models[selected], symbol,
                                   buffers[lane])) {
                return Status::kInvalid;  // zero frequency
            }

            lane = lane == 0 ? lanes - 1 : lane - 1;
        }
    }

    for (std::uint32_t index = 0; index < lanes; ++index) {
        buffers[index].finish();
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
    if (model.ctx_bits > 8) {
        return Status::kInvalid;  // LitModel has at most 2^8 contexts
    }
    const std::size_t context_count = std::size_t{1} << model.ctx_bits;
    const bool compact = model.ctx_bits >= 4;
    if (compact) {
        // The escape target must exist whenever LIT carries symbols.
        if (!model.has_table(0)) {
            return Status::kCorrupt;
        }
        if (model.cum.size() < context_count * detail::kLitSymbols ||
            model.coarse.size() < context_count * detail::kLitCoarseBuckets) {
            return Status::kInvalid;
        }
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
    const LitContexts contexts = make_contexts(model, params, payload_base, compact, compact);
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
