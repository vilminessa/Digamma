#include "digamma/codec/rans/codec.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <new>
#include <span>
#include <vector>

#include "digamma/codec/detail/rans/model.hpp"
#include "digamma/codec/detail/rans/reciprocal.hpp"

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
    if (!table_matches(table, params)) {
        return Status::kInvalid;
    }

    out.state.assign(lanes, params.lower_bound);
    out.regions.assign(lanes, {});

    // Exact division by the per-symbol frequency without a hardware divide.
    std::array<Reciprocal, kSymbols> reciprocals{};
    for (std::size_t symbol = 0; symbol < kSymbols; ++symbol) {
        if (table.freq[symbol] != 0) {
            reciprocals[symbol] = make_reciprocal(table.freq[symbol]);
        }
    }

    // xm = ((L >> scale_bits) << 8) * f, the smallest state that must be
    // renormalised before the step.
    const std::uint64_t renorm_base =
        static_cast<std::uint64_t>(params.lower_bound >> params.scale_bits) << 8;

    // Symbol i belongs to lane i mod N; walking backwards the lane counter
    // just decrements with wrap-around.
    std::size_t lane = symbols.empty() ? 0 : (symbols.size() - 1) % lanes;
    for (std::size_t index = symbols.size(); index-- > 0;) {
        const std::uint8_t symbol = std::to_integer<std::uint8_t>(symbols[index]);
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
        const Division division = divide(state, reciprocals[symbol]);
        state = division.quotient * params.scale + division.remainder + cum;
        out.state[lane] = state;

        lane = lane == 0 ? lanes - 1 : lane - 1;
    }

    // Bytes were emitted last-to-first, so each region is reversed at the end.
    for (std::vector<std::byte>& region : out.regions) {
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
    std::array<std::uint32_t, kMaxLanes> x{};
    std::array<std::size_t, kMaxLanes> offset{};
    std::array<std::size_t, kMaxLanes> cursor{};
    std::size_t running = 0;
    for (std::size_t lane = 0; lane < lanes; ++lane) {
        if (state[lane] == 0 || static_cast<std::uint64_t>(state[lane]) >= state_limit) {
            return Status::kInvalid;
        }
        x[lane] = state[lane];
        offset[lane] = running;
        running += lane_len[lane];
    }

    const std::uint32_t scale_bits = params.scale_bits;
    const std::uint32_t scale_mask = params.scale - 1;
    std::size_t lane = 0;
    for (std::uint32_t index = 0; index < raw_size; ++index) {
        const std::uint32_t slot = x[lane] & scale_mask;
        const std::uint32_t entry = lut.entries[slot];

        out[index] = static_cast<std::byte>(lut_symbol(entry));
        x[lane] = lut_freq(entry, scale_bits, scale_mask) * (x[lane] >> scale_bits) + slot -
                  lut_cum(entry, scale_mask);

        while (x[lane] < params.lower_bound) {
            if (cursor[lane] == lane_len[lane]) {
                return Status::kTruncated;
            }
            const std::size_t position = offset[lane] + cursor[lane];
            x[lane] = (x[lane] << 8) | std::to_integer<std::uint32_t>(payload[position]);
            ++cursor[lane];
        }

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
    return Status::kOk;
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
