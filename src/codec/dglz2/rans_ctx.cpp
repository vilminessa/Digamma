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

Status encode_lit(std::span<const std::byte> symbols, const LitModel& model, const rans::CoderParams& params,
                  std::uint32_t lanes, rans::EncoderOutput& out) {
    if (!params.valid()) {
        return Status::kInvalid;
    }
    if (lanes == 0 || lanes > rans::kMaxLanes) {
        return Status::kInvalid;
    }

    out.state.assign(lanes, params.lower_bound);
    out.regions.assign(lanes, {});

    const std::uint64_t renorm_base = static_cast<std::uint64_t>(params.lower_bound >> params.scale_bits) << 8;
    // Cached multiply-shift reciprocals: magic = floor(2^32 / freq), so the
    // quotient is at most one too small (state < 2^31, freq <= 4096) and one
    // correction step makes it exact. The 64-bit product never overflows:
    // state * magic < 2^31 * 2^32 = 2^63. Zero means "not computed yet".
    std::array<std::array<std::uint64_t, rans::kSymbols>, kMaxContexts> magics{};
    for (std::size_t index = symbols.size(); index-- > 0;) {
        const std::size_t lane = index % lanes;
        const std::uint8_t symbol = symbol_at(symbols, index);
        const std::uint8_t context =
            index == 0 ? std::uint8_t{0} : context_of(symbol_at(symbols, index - 1), model.ctx_bits);
        if ((model.presence & static_cast<std::uint8_t>(1u << context)) == 0) {
            return Status::kInvalid;
        }
        const rans::FrequencyTable& table = model.tables[context];
        const std::uint32_t freq = table.freq[symbol];
        const std::uint32_t cum = table.cum[symbol];
        if (freq == 0) {
            return Status::kInvalid;
        }

        std::uint32_t state = out.state[lane];
        const std::uint64_t limit = renorm_base * freq;
        while (static_cast<std::uint64_t>(state) >= limit) {
            out.regions[lane].push_back(static_cast<std::byte>(state & 0xFFu));
            state >>= 8;
        }
        std::uint64_t& magic = magics[context][symbol];
        if (magic == 0) {
            magic = (1ull << 32) / freq;
        }
        const std::uint32_t quotient =
            static_cast<std::uint32_t>((static_cast<std::uint64_t>(state) * magic) >> 32);
        const std::uint32_t remainder = state - quotient * freq;
        const std::uint32_t corrected = remainder >= freq ? quotient + 1 : quotient;
        const std::uint32_t true_remainder = remainder >= freq ? remainder - freq : remainder;
        state = corrected * params.scale + true_remainder + cum;
        out.state[lane] = state;
    }

    for (std::vector<std::byte>& region : out.regions) {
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
