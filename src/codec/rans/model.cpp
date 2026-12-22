#include "digamma/codec/detail/rans/model.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace digamma::codec::rans {

std::uint32_t total(const std::array<std::uint16_t, kSymbols>& freq) noexcept {
    std::uint32_t sum = 0;
    for (const std::uint16_t value : freq) {
        sum += value;
    }
    return sum;
}

void build_cum(const std::array<std::uint16_t, kSymbols>& freq,
               std::array<std::uint16_t, kSymbols>& cum) noexcept {
    std::uint32_t running = 0;
    for (std::size_t symbol = 0; symbol < kSymbols; ++symbol) {
        cum[symbol] = static_cast<std::uint16_t>(running);
        running += freq[symbol];
    }
}

Status normalize(const std::array<std::uint64_t, kSymbols>& histogram,
                 std::uint64_t total_samples,
                 std::uint32_t scale,
                 std::array<std::uint16_t, kSymbols>& freq) noexcept {
    freq.fill(0);
    if (scale == 0 || scale > 0xFFFFu || total_samples == 0) {
        return Status::kInvalid;
    }
    if (total_samples > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        // Remainders are tracked as int64 below: the casts and the subtraction
        // would be undefined for a larger total.
        return Status::kInvalid;
    }

    // total_samples is documented as the sum of the histogram; reject a
    // mismatch instead of silently scaling by a wrong denominator.
    std::uint64_t histogram_sum = 0;
    for (const std::uint64_t count : histogram) {
        if (histogram_sum > std::numeric_limits<std::uint64_t>::max() - count) {
            return Status::kInvalid;
        }
        histogram_sum += count;
    }
    if (histogram_sum != total_samples) {
        return Status::kInvalid;
    }

    std::array<std::uint16_t, kSymbols> nonzero{};
    std::size_t count = 0;
    for (std::size_t symbol = 0; symbol < kSymbols; ++symbol) {
        if (histogram[symbol] != 0) {
            nonzero[count] = static_cast<std::uint16_t>(symbol);
            ++count;
        }
    }
    if (count == 0) {
        return Status::kInvalid;
    }
    if (count == 1) {
        freq[nonzero[0]] = static_cast<std::uint16_t>(scale);
        return Status::kOk;
    }

    std::array<std::int64_t, kSymbols> remainder{};
    std::int64_t sum = 0;
    for (std::size_t index = 0; index < count; ++index) {
        const std::size_t symbol = nonzero[index];
        // histogram[symbol] <= total_samples, but both factors are 64-bit:
        // reject a product that would wrap instead of normalising garbage.
        if (histogram[symbol] > std::numeric_limits<std::uint64_t>::max() /
                                      static_cast<std::uint64_t>(scale)) {
            return Status::kInvalid;
        }
        const std::uint64_t scaled = histogram[symbol] * static_cast<std::uint64_t>(scale);
        const std::uint64_t quotient = scaled / total_samples;
        remainder[symbol] = static_cast<std::int64_t>(scaled % total_samples);
        const std::uint64_t value = quotient == 0 ? 1 : quotient;
        freq[symbol] = static_cast<std::uint16_t>(value);
        sum += static_cast<std::int64_t>(value);
    }

    const std::int64_t target = static_cast<std::int64_t>(scale);

    // Too few slots: hand them to the symbol with the largest remainder, then
    // histogram count, then the smallest symbol index.
    while (sum < target) {
        std::size_t best = 0;
        bool have_best = false;
        for (std::size_t index = 0; index < count; ++index) {
            const std::size_t symbol = nonzero[index];
            if (!have_best || remainder[symbol] > remainder[best] ||
                (remainder[symbol] == remainder[best] && histogram[symbol] > histogram[best])) {
                best = symbol;
                have_best = true;
            }
        }
        if (!have_best) {
            return Status::kInvalid;
        }
        ++freq[best];
        ++sum;
        remainder[best] -= static_cast<std::int64_t>(total_samples);
    }

    // Too many slots: take them back from the most frequent symbol (largest
    // frequency, then histogram count, then smallest index), never below one.
    while (sum > target) {
        std::size_t best = 0;
        bool have_best = false;
        for (std::size_t index = 0; index < count; ++index) {
            const std::size_t symbol = nonzero[index];
            if (freq[symbol] <= 1) {
                continue;
            }
            if (!have_best || freq[symbol] > freq[best] ||
                (freq[symbol] == freq[best] && histogram[symbol] > histogram[best])) {
                best = symbol;
                have_best = true;
            }
        }
        if (!have_best) {
            return Status::kInvalid;
        }
        --freq[best];
        --sum;
    }

    return sum == target ? Status::kOk : Status::kInvalid;
}

Status build_lut(const FrequencyTable& table, std::uint32_t scale, DecodeTable& lut) {
    if (scale == 0 || scale > kScale) {
        return Status::kInvalid;
    }
    if (std::has_single_bit(scale) == false) {
        return Status::kInvalid;
    }
    if (total(table.freq) != scale) {
        return Status::kInvalid;
    }

    std::array<std::uint16_t, kSymbols> cum{};
    build_cum(table.freq, cum);
    if (cum != table.cum) {
        return Status::kInvalid;
    }

    const std::uint32_t scale_bits = static_cast<std::uint32_t>(std::countr_zero(scale));
    lut.entries.assign(scale, 0);
    for (std::size_t symbol = 0; symbol < kSymbols; ++symbol) {
        const std::uint32_t freq = table.freq[symbol];
        const std::uint32_t base = cum[symbol];
        const std::uint32_t packed_symbol = static_cast<std::uint32_t>(symbol) << 24;
        const std::uint32_t packed_freq = (freq - 1) << scale_bits;
        for (std::uint32_t offset = 0; offset < freq; ++offset) {
            lut.entries[base + offset] = packed_symbol | packed_freq | base;
        }
    }
    return Status::kOk;
}

}  // namespace digamma::codec::rans
