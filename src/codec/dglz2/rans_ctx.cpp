#include "rans_ctx.hpp"

#include <algorithm>
#include <array>

namespace digamma::codec::dglz2 {
namespace {

[[nodiscard]] std::uint8_t context_of(std::uint8_t previous, std::uint8_t ctx_bits) noexcept {
    if (ctx_bits == 0) {
        return 0;
    }
    return static_cast<std::uint8_t>(previous >> (8 - ctx_bits));
}

[[nodiscard]] std::uint8_t symbol_at(std::span<const std::byte> symbols, std::size_t index) noexcept {
    return std::to_integer<std::uint8_t>(symbols[index]);
}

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

    // Two renormalisation bytes per symbol per lane is the worst case for
    // scale_bits <= 12; regions are trimmed after the loop.
    const std::size_t count = symbols.size();
    std::array<std::byte*, rans::kMaxLanes> cursor{};
    for (std::uint32_t index = 0; index < lanes; ++index) {
        const std::size_t lane_symbols = count / lanes + ((count % lanes) > index ? 1 : 0);
        out.regions[index].resize(lane_symbols * 2);
        cursor[index] = out.regions[index].empty() ? nullptr : out.regions[index].data();
    }

    if (count != 0) {
        std::size_t lane = (count - 1) % lanes;
        for (std::size_t index = count; index-- > 0;) {
            const std::uint8_t symbol = symbol_at(symbols, index);
            const std::uint8_t context = index == 0
                                             ? std::uint8_t{0}
                                             : context_of(symbol_at(symbols, index - 1), model.ctx_bits);
            if ((model.presence & static_cast<std::uint8_t>(1u << context)) == 0) {
                return Status::kInvalid;
            }
            const rans::EncodeModel& encode_model = encode_models[context];
            const std::uint64_t limit = encode_model.limits[symbol];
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
            const rans::Division division = rans::divide(state, encode_model.reciprocals[symbol]);
            state = division.quotient * encode_model.scale + division.remainder +
                    encode_model.cum[symbol];
            out.state[lane] = state;

            lane = lane == 0 ? lanes - 1 : lane - 1;
        }
    }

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

    std::uint64_t payload_total = 0;
    for (const std::uint32_t length : lane_len) {
        payload_total += length;
    }
    if (payload_total != payload.size()) {
        return Status::kInvalid;
    }

    const std::uint64_t state_limit = static_cast<std::uint64_t>(params.lower_bound) << 8;
    std::array<std::uint32_t, rans::kMaxLanes> x{};
    std::array<std::size_t, rans::kMaxLanes> offset{};
    std::array<std::size_t, rans::kMaxLanes> cursor{};
    std::size_t running = 0;
    for (std::size_t lane = 0; lane < lanes; ++lane) {
        if (state[lane] == 0 || static_cast<std::uint64_t>(state[lane]) >= state_limit) {
            return Status::kInvalid;
        }
        x[lane] = state[lane];
        offset[lane] = running;
        running += lane_len[lane];
    }

    std::vector<std::byte> result(raw_size);
    const std::uint32_t scale_bits = params.scale_bits;
    const std::uint32_t scale_mask = params.scale - 1;
    std::uint8_t previous = 0;
    std::size_t lane = 0;
    for (std::uint32_t index = 0; index < raw_size; ++index) {
        const std::uint8_t context = context_of(previous, model.ctx_bits);
        if ((model.presence & static_cast<std::uint8_t>(1u << context)) == 0) {
            return Status::kCorrupt;
        }
        const rans::DecodeTable& lut = model.luts[context];
        if (lut.entries.size() != params.scale) {
            return Status::kInvalid;
        }

        const std::uint32_t slot = x[lane] & scale_mask;
        const std::uint32_t entry = lut.entries[slot];
        const std::uint8_t symbol = rans::lut_symbol(entry);
        result[index] = static_cast<std::byte>(symbol);
        x[lane] = rans::lut_freq(entry, scale_bits, scale_mask) * (x[lane] >> scale_bits) + slot -
                  rans::lut_cum(entry, scale_mask);

        while (x[lane] < params.lower_bound) {
            if (cursor[lane] == lane_len[lane]) {
                return Status::kTruncated;
            }
            const std::size_t position = offset[lane] + cursor[lane];
            x[lane] = (x[lane] << 8) | std::to_integer<std::uint32_t>(payload[position]);
            ++cursor[lane];
        }

        previous = symbol;
        if (++lane == lanes) {
            lane = 0;
        }
    }

    for (std::size_t check = 0; check < lanes; ++check) {
        if (x[check] != params.lower_bound) {
            return Status::kCorrupt;
        }
        if (cursor[check] != lane_len[check]) {
            return Status::kCorrupt;
        }
    }

    out = std::move(result);
    return Status::kOk;
}

}  // namespace digamma::codec::dglz2
