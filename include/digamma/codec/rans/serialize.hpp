#pragma once

// On-disk structures of the rANS layer: the CODX codec descriptor and the
// substream frame. All multi-byte fields are little-endian.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/rans/codec.hpp"
#include "digamma/codec/rans/common.hpp"

namespace digamma::codec::rans {

// "rANS" stored as a little-endian u32.
inline constexpr std::uint32_t kDescriptorMagic = 0x534E4172u;
inline constexpr std::uint8_t kFormatVersion = 1;

// magic u32 | version u8 | lanes u8 | scale_bits u8 | flags u8 | reserved u16
// | freq[256] u16 = 4 + 1 + 1 + 1 + 1 + 2 + 512 bytes.
inline constexpr std::size_t kDescriptorSize = 522;

struct Descriptor {
    std::uint8_t lanes = static_cast<std::uint8_t>(kDefaultLanes);
    FrequencyTable table;
};

// Serialises the descriptor. Only the v1 format (scale_bits = 12, flags = 0)
// is produced, so the table must sum to kScale.
[[nodiscard]] Status write_descriptor(const Descriptor& descriptor, std::vector<std::byte>& out);

// Parses a descriptor, validating magic, version, lane count, scale bits,
// flags, reserved field and the frequency sum. `consumed` is set on success.
[[nodiscard]] Status read_descriptor(std::span<const std::byte> data,
                                    Descriptor& out,
                                    std::size_t& consumed);

// A parsed substream: raw_size u32 | state[N] u32 | lane_len[N] u32 | payload.
// `payload` points into the buffer passed to read_frame.
struct FrameView {
    std::uint32_t raw_size = 0;
    std::vector<std::uint32_t> state;
    std::vector<std::uint32_t> lane_len;
    std::span<const std::byte> payload;
};

// Serialises the header and the concatenated lane regions. Rejects a zero
// raw size, a bad lane count and a region that does not fit in u32.
[[nodiscard]] Status write_frame(const EncoderOutput& encoded,
                                std::uint32_t raw_size,
                                std::vector<std::byte>& out);

// Parses a frame for a known lane count. The payload is the rest of the
// buffer, and the sum of lane_len must match its size. `consumed` is set on
// success.
[[nodiscard]] Status read_frame(std::span<const std::byte> data,
                               std::uint32_t lanes,
                               FrameView& out,
                               std::size_t& consumed);

}  // namespace digamma::codec::rans
