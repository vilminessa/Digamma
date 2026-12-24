#include "tables.hpp"

#include <array>
#include <bit>

#include "digamma/codec/detail/byte_io.hpp"
#include "digamma/codec/detail/rans/model.hpp"

namespace digamma::codec::dglz2 {
namespace {

[[nodiscard]] std::size_t present_count(const rans::FrequencyTable& table) noexcept {
    std::size_t count = 0;
    for (const std::uint16_t frequency : table.freq) {
        if (frequency != 0) {
            ++count;
        }
    }
    return count;
}

[[nodiscard]] std::size_t bitmap_count(std::span<const std::byte> bitmap) noexcept {
    std::size_t count = 0;
    for (const std::byte value : bitmap) {
        count += static_cast<std::size_t>(std::popcount(std::to_integer<std::uint8_t>(value)));
    }
    return count;
}

}  // namespace

std::size_t table_size(const rans::FrequencyTable& table, bool sparse) noexcept {
    if (!sparse) {
        return kDenseTableBytes;
    }
    return kSymbolBitmapBytes + 2 * present_count(table);
}

void append_table(const rans::FrequencyTable& table, bool sparse, std::vector<std::byte>& out) {
    if (!sparse) {
        for (const std::uint16_t frequency : table.freq) {
            std::byte encoded[2];
            store_u16_le(encoded, frequency);
            out.push_back(encoded[0]);
            out.push_back(encoded[1]);
        }
        return;
    }

    std::array<std::byte, kSymbolBitmapBytes> bitmap{};
    for (std::size_t symbol = 0; symbol < rans::kSymbols; ++symbol) {
        if (table.freq[symbol] != 0) {
            bitmap[symbol / 8] = static_cast<std::byte>(
                std::to_integer<std::uint8_t>(bitmap[symbol / 8]) | (1u << (symbol % 8)));
        }
    }
    out.insert(out.end(), bitmap.begin(), bitmap.end());
    for (const std::uint16_t frequency : table.freq) {
        if (frequency == 0) {
            continue;
        }
        std::byte encoded[2];
        store_u16_le(encoded, frequency);
        out.push_back(encoded[0]);
        out.push_back(encoded[1]);
    }
}

Status read_table(std::span<const std::byte> data, std::size_t& cursor, bool sparse,
                  rans::FrequencyTable& out) noexcept {
    out = rans::FrequencyTable{};
    if (cursor > data.size()) {
        return Status::kTruncated;
    }
    if (!sparse) {
        if (data.size() - cursor < kDenseTableBytes) {
            return Status::kTruncated;
        }
        for (std::size_t symbol = 0; symbol < rans::kSymbols; ++symbol) {
            out.freq[symbol] = load_u16_le(data.data() + cursor + 2 * symbol);
        }
        cursor += kDenseTableBytes;
        return rans::total(out.freq) == rans::kScale ? Status::kOk : Status::kInvalid;
    }

    if (data.size() - cursor < kSymbolBitmapBytes) {
        return Status::kTruncated;
    }
    const std::span<const std::byte> bitmap = data.subspan(cursor, kSymbolBitmapBytes);
    cursor += kSymbolBitmapBytes;
    const std::size_t count = bitmap_count(bitmap);
    if (count == 0) {
        return Status::kInvalid;  // K >= 1
    }
    if (count > (data.size() - cursor) / 2) {
        return Status::kTruncated;
    }

    std::uint32_t sum = 0;
    std::size_t written = 0;
    for (std::size_t symbol = 0; symbol < rans::kSymbols; ++symbol) {
        if ((std::to_integer<std::uint8_t>(bitmap[symbol / 8]) & (1u << (symbol % 8))) == 0) {
            continue;
        }
        const std::uint16_t frequency = load_u16_le(data.data() + cursor + 2 * written);
        if (frequency == 0) {
            return Status::kInvalid;  // present symbol with no weight
        }
        out.freq[symbol] = frequency;
        sum += frequency;
        ++written;
    }
    cursor += count * 2;
    return sum == rans::kScale ? Status::kOk : Status::kInvalid;
}

}  // namespace digamma::codec::dglz2
