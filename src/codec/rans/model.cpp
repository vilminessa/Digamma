#include "digamma/codec/rans/model.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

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
    if (scale == 0 || scale > 0xFFFFu) {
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

    lut.entries.assign(scale, LutEntry{});
    for (std::size_t symbol = 0; symbol < kSymbols; ++symbol) {
        const std::uint16_t freq = table.freq[symbol];
        const std::uint16_t base = cum[symbol];
        for (std::uint16_t offset = 0; offset < freq; ++offset) {
            LutEntry& entry = lut.entries[static_cast<std::size_t>(base) + offset];
            entry.symbol = static_cast<std::uint8_t>(symbol);
            entry.freq = freq;
            entry.cum = base;
        }
    }
    return Status::kOk;
}

}  // namespace digamma::codec::rans
