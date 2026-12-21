#pragma once

// rANS encoder and decoder with interleaved lanes.
//
// Symbol i is handled by lane i mod N. The encoder walks the input backwards
// and emits bytes into per-lane regions; the decoder walks it forwards and
// renormalises after each step.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/rans/common.hpp"
#include "digamma/codec/detail/rans/model.hpp"

namespace digamma::codec::rans {

struct EncoderOutput {
    std::vector<std::uint32_t> state;              // one final state per lane
    std::vector<std::vector<std::byte>> regions;   // one renormalisation region per lane
};

// Encodes `symbols` with the given model. Every symbol must have a non-zero
// frequency. Returns kInvalid on bad parameters, lane count or table.
[[nodiscard]] Status encode(std::span<const std::byte> symbols,
                           const FrequencyTable& table,
                           const CoderParams& params,
                           std::uint32_t lanes,
                           EncoderOutput& out);

// Decodes `raw_size` symbols from the per-lane states, lengths and payload.
// The payload is the concatenation of the lane regions in lane order.
//
// `max_output` is the caller's output budget: raw_size larger than it is
// rejected before anything is allocated or decoded. This keeps a hostile
// frame from requesting gigabytes of output from a few bytes of payload
// (a degenerate table can decode symbols without consuming any payload).
//
// Validates lanes, lengths, initial states and the final state; returns
// kInvalid, kTruncated or kCorrupt as described in the format specification.
[[nodiscard]] Status decode(std::span<const std::uint32_t> state,
                           std::span<const std::uint32_t> lane_len,
                           std::span<const std::byte> payload,
                           std::uint32_t raw_size,
                           std::size_t max_output,
                           const DecodeTable& lut,
                           const CoderParams& params,
                           std::uint32_t lanes,
                           std::vector<std::byte>& out);

// Allocation-free variant: writes exactly raw_size symbols into `out` (which
// must be that large). Never throws.
[[nodiscard]] Status decode_into(std::span<const std::uint32_t> state,
                                std::span<const std::uint32_t> lane_len,
                                std::span<const std::byte> payload,
                                std::uint32_t raw_size,
                                std::size_t max_output,
                                const DecodeTable& lut,
                                const CoderParams& params,
                                std::uint32_t lanes,
                                std::span<std::byte> out) noexcept;

// Compatibility overload for callers that do not pass an output budget yet.
// It forwards with max_output = raw_size, which preserves the old behaviour
// but offers no amplification protection; new callers should use the overload
// above with their own limit.
[[nodiscard]] Status decode(std::span<const std::uint32_t> state,
                           std::span<const std::uint32_t> lane_len,
                           std::span<const std::byte> payload,
                           std::uint32_t raw_size,
                           const DecodeTable& lut,
                           const CoderParams& params,
                           std::uint32_t lanes,
                           std::vector<std::byte>& out);

}  // namespace digamma::codec::rans
