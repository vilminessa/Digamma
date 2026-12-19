#include "digamma/codec/rans/serialize.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace digamma::codec::rans {
namespace {

// Local little-endian helpers: the rANS layer does not depend on digamma::util.
[[nodiscard]] constexpr std::uint16_t load_u16_le(const std::byte* data) noexcept {
    const std::uint16_t low = std::to_integer<std::uint16_t>(data[0]);
    const std::uint16_t high = std::to_integer<std::uint16_t>(data[1]);
    return static_cast<std::uint16_t>(low | static_cast<std::uint16_t>(high << 8));
}

[[nodiscard]] constexpr std::uint32_t load_u32_le(const std::byte* data) noexcept {
    std::uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
        value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(data[index]))
                 << (8 * index);
    }
    return value;
}

constexpr void store_u16_le(std::byte* out, std::uint16_t value) noexcept {
    out[0] = static_cast<std::byte>(value & 0xFFu);
    out[1] = static_cast<std::byte>((value >> 8) & 0xFFu);
}

constexpr void store_u32_le(std::byte* out, std::uint32_t value) noexcept {
    for (int index = 0; index < 4; ++index) {
        out[index] = static_cast<std::byte>((value >> (8 * index)) & 0xFFu);
    }
}

[[nodiscard]] bool table_matches_scale(const FrequencyTable& table) {
    if (total(table.freq) != kScale) {
        return false;
    }
    std::array<std::uint16_t, kSymbols> expected{};
    build_cum(table.freq, expected);
    return expected == table.cum;
}

}  // namespace

Status write_descriptor(const Descriptor& descriptor, std::vector<std::byte>& out) {
    if (descriptor.lanes == 0 || descriptor.lanes > kMaxLanes) {
        return Status::kInvalid;
    }
    if (!table_matches_scale(descriptor.table)) {
        return Status::kInvalid;
    }

    out.assign(kDescriptorSize, std::byte{0});
    std::byte* cursor = out.data();
    store_u32_le(cursor, kDescriptorMagic);
    cursor += 4;
    *cursor++ = std::byte{kFormatVersion};
    *cursor++ = std::byte{descriptor.lanes};
    *cursor++ = std::byte{static_cast<std::uint8_t>(kScaleBits)};
    *cursor++ = std::byte{0};  // flags: format A only
    store_u16_le(cursor, 0);   // reserved
    cursor += 2;
    for (std::size_t symbol = 0; symbol < kSymbols; ++symbol) {
        store_u16_le(cursor + 2 * symbol, descriptor.table.freq[symbol]);
    }
    return Status::kOk;
}

Status read_descriptor(std::span<const std::byte> data, Descriptor& out, std::size_t& consumed) {
    if (data.size() < kDescriptorSize) {
        return Status::kTruncated;
    }

    const std::byte* cursor = data.data();
    if (load_u32_le(cursor) != kDescriptorMagic) {
        return Status::kInvalid;
    }
    cursor += 4;

    const std::uint8_t version = std::to_integer<std::uint8_t>(*cursor++);
    if (version != kFormatVersion) {
        return Status::kInvalid;
    }

    const std::uint8_t lanes = std::to_integer<std::uint8_t>(*cursor++);
    if (lanes == 0 || lanes > kMaxLanes) {
        return Status::kInvalid;
    }

    const std::uint8_t scale_bits = std::to_integer<std::uint8_t>(*cursor++);
    if (scale_bits != kScaleBits) {
        return Status::kInvalid;
    }

    const std::uint8_t flags = std::to_integer<std::uint8_t>(*cursor++);
    if (flags != 0) {
        return Status::kInvalid;  // bit 0 (sparse format B) is reserved and rejected
    }

    if (load_u16_le(cursor) != 0) {
        return Status::kInvalid;
    }
    cursor += 2;

    Descriptor parsed;
    parsed.lanes = lanes;
    for (std::size_t symbol = 0; symbol < kSymbols; ++symbol) {
        parsed.table.freq[symbol] = load_u16_le(cursor + 2 * symbol);
    }
    if (total(parsed.table.freq) != kScale) {
        return Status::kInvalid;
    }
    build_cum(parsed.table.freq, parsed.table.cum);

    out = parsed;
    consumed = kDescriptorSize;
    return Status::kOk;
}

Status write_frame(const EncoderOutput& encoded, std::uint32_t raw_size,
                   std::vector<std::byte>& out) {
    const std::size_t lanes = encoded.state.size();
    if (lanes == 0 || lanes > kMaxLanes || encoded.regions.size() != lanes) {
        return Status::kInvalid;
    }
    if (raw_size == 0) {
        return Status::kInvalid;
    }

    std::size_t payload_size = 0;
    for (const std::vector<std::byte>& region : encoded.regions) {
        if (region.size() > std::numeric_limits<std::uint32_t>::max()) {
            return Status::kInvalid;
        }
        payload_size += region.size();
    }

    const std::size_t header = 4 + 8 * lanes;
    out.assign(header + payload_size, std::byte{0});

    std::byte* cursor = out.data();
    store_u32_le(cursor, raw_size);
    cursor += 4;
    for (const std::uint32_t state : encoded.state) {
        store_u32_le(cursor, state);
        cursor += 4;
    }
    for (const std::vector<std::byte>& region : encoded.regions) {
        store_u32_le(cursor, static_cast<std::uint32_t>(region.size()));
        cursor += 4;
    }
    for (const std::vector<std::byte>& region : encoded.regions) {
        for (const std::byte value : region) {
            *cursor++ = value;
        }
    }
    return Status::kOk;
}

Status read_frame(std::span<const std::byte> data, std::uint32_t lanes,
                  FrameView& out, std::size_t& consumed) {
    if (lanes == 0 || lanes > kMaxLanes) {
        return Status::kInvalid;
    }
    const std::size_t header = 4 + 8 * static_cast<std::size_t>(lanes);
    if (data.size() < header) {
        return Status::kTruncated;
    }

    const std::byte* cursor = data.data();
    FrameView parsed;
    parsed.raw_size = load_u32_le(cursor);
    cursor += 4;
    if (parsed.raw_size == 0) {
        return Status::kInvalid;
    }

    parsed.state.resize(lanes);
    for (std::size_t lane = 0; lane < lanes; ++lane) {
        parsed.state[lane] = load_u32_le(cursor);
        cursor += 4;
    }

    parsed.lane_len.resize(lanes);
    std::uint64_t length_sum = 0;
    for (std::size_t lane = 0; lane < lanes; ++lane) {
        parsed.lane_len[lane] = load_u32_le(cursor);
        cursor += 4;
        length_sum += parsed.lane_len[lane];
    }

    const std::size_t payload_size = data.size() - header;
    if (length_sum != payload_size) {
        return Status::kInvalid;
    }
    parsed.payload = data.subspan(header, payload_size);

    out = std::move(parsed);
    consumed = data.size();
    return Status::kOk;
}

}  // namespace digamma::codec::rans
