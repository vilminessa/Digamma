#include "digamma/codec/rans/codec.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace digamma::codec::rans {
namespace {

[[nodiscard]] bool table_matches(const FrequencyTable& table, const Params& params) {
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
              const Params& params,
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

    // xm = ((L >> scale_bits) << 8) * f, the smallest state that must be
    // renormalised before the step.
    const std::uint64_t renorm_base =
        static_cast<std::uint64_t>(params.lower_bound >> params.scale_bits) << 8;

    for (std::size_t index = symbols.size(); index-- > 0;) {
        const std::size_t lane = index % lanes;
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
        state = (state / freq) * params.scale + (state % freq) + cum;
        out.state[lane] = state;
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
              const DecodeTable& lut,
              const Params& params,
              std::uint32_t lanes,
              std::vector<std::byte>& out) {
    if (!params.valid()) {
        return Status::kInvalid;
    }
    if (lanes == 0 || lanes > kMaxLanes) {
        return Status::kInvalid;
    }
    if (state.size() != lanes || lane_len.size() != lanes) {
        return Status::kInvalid;
    }
    if (raw_size == 0 || lut.entries.size() != params.scale) {
        return Status::kInvalid;
    }

    std::uint64_t payload_total = 0;
    for (const std::uint32_t length : lane_len) {
        payload_total += length;
    }
    if (payload_total != payload.size()) {
        return Status::kInvalid;
    }

    std::vector<std::uint32_t> x(state.begin(), state.end());
    std::vector<std::size_t> offset(lanes, 0);
    std::vector<std::size_t> cursor(lanes, 0);
    std::size_t running = 0;
    for (std::size_t lane = 0; lane < lanes; ++lane) {
        offset[lane] = running;
        running += lane_len[lane];
    }

    std::vector<std::byte> result;
    const std::size_t reserve = std::min<std::size_t>(
        raw_size, payload.size() * 2 + 64);
    result.reserve(reserve);

    const std::uint32_t slot_mask = params.scale - 1;
    for (std::uint32_t index = 0; index < raw_size; ++index) {
        const std::size_t lane = index % lanes;
        const std::uint32_t slot = x[lane] & slot_mask;
        const LutEntry& entry = lut.entries[slot];

        result.push_back(static_cast<std::byte>(entry.symbol));
        x[lane] = static_cast<std::uint32_t>(entry.freq) * (x[lane] >> params.scale_bits) +
                  slot - static_cast<std::uint32_t>(entry.cum);

        while (x[lane] < params.lower_bound) {
            if (cursor[lane] == lane_len[lane]) {
                return Status::kTruncated;
            }
            const std::size_t position = offset[lane] + cursor[lane];
            x[lane] = (x[lane] << 8) | std::to_integer<std::uint32_t>(payload[position]);
            ++cursor[lane];
        }
    }

    for (std::size_t lane = 0; lane < lanes; ++lane) {
        if (x[lane] != params.lower_bound) {
            return Status::kCorrupt;
        }
        if (cursor[lane] != lane_len[lane]) {
            return Status::kCorrupt;
        }
    }

    out = std::move(result);
    return Status::kOk;
}

}  // namespace digamma::codec::rans
