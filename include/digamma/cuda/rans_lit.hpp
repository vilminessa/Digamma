#pragma once

// GPU implementation of the context-modelled LIT rANS used by DGLZ2
// (digamma::codec::dglz2::encode_lit / decode_lit). Only available in a CUDA
// build (DIGAMMA_WITH_CUDA=ON).
//
// The LIT model selects the frequency table per symbol: the context of symbol
// i is the high ctx_bits bits of symbol i-1, reset to 0 at the segment start.

#include <cstddef>
#include <cstdint>
#include <span>

#include "digamma/config.hpp"

#if DIGAMMA_HAS_CUDA

#include "digamma/core/errors.hpp"
#include "digamma/core/resources.hpp"
#include "digamma/cuda/buffer.hpp"
#include "digamma/cuda/rans.hpp"  // RansStatus, kNoFailedFrame

namespace digamma::cuda {

// Frequency models of one LIT block, packed as in the DGLZ2 payload: bit c of
// `presence` is set when context c has a table, and the tables of the present
// contexts follow in increasing c order, 256 u16 each (each sums to M = 4096).
struct RansLitModel {
    std::uint8_t ctx_bits = 0;              // 0..3
    std::uint8_t presence = 0;              // 2^ctx_bits bits
    std::span<const std::uint16_t> tables;  // popcount(presence) * 256 entries
};

// One LIT segment handed to the encoder.
struct RansEncodeLitInput {
    std::span<const std::byte> symbols;
    // Byte offset of the serialised frame inside the payload buffer. The slot
    // needs room for the worst case: 4 + 8*lanes + 2*symbols bytes.
    std::uint32_t out_offset = 0;
};

struct RansEncodeLitStats {
    std::uint64_t frames = 0;
    std::uint64_t symbols = 0;    // sum of the input symbol counts
    std::uint64_t bytes_out = 0;  // serialised frame bytes (header + regions)
};

// Encodes every LIT segment on the GPU with the interleaved rANS of the DGLZ2
// LIT stream (M = 4096, L = 2^23, 32-bit state, byte renormalisation, symbol i
// on lane i mod lanes, context = high ctx_bits of the previous symbol).
//
// The model must be consistent: ctx_bits 0..3, presence inside 2^ctx_bits
// bits, popcount(presence) tables of 256 entries summing to 4096. lanes must
// be 1..32, every segment non-empty and the slots disjoint. The call
// synchronizes before returning. A symbol whose context has no table or whose
// frequency is zero is rejected with kInvalidArgument, like the CPU encoder.
[[nodiscard]] core::Result<RansEncodeLitStats, core::ResourceError> rans_encode_lit_frames(
    const RansLitModel& model,
    std::uint32_t lanes,
    std::span<const RansEncodeLitInput> frames,
    std::span<std::byte> payload_out,
    Stream& stream);

// One serialised LIT frame to decode:
//   u32 raw_size | u32 state[lanes] | u32 lane_len[lanes] | payload
struct RansDecodeLitInput {
    std::span<const std::byte> frame;
    std::uint32_t raw_size = 0;  // must equal the header's raw_size
    std::uint32_t out_offset = 0;
};

// Aggregate result of one rans_decode_lit_frames() call. The statuses of the
// frames follow the CPU decoder's error order: the frame status is the error of
// the lowest symbol index that failed (truncated and corrupt are distinguished
// by that index, not by severity).
struct RansDecodeLitStats {
    std::uint64_t frames = 0;
    std::uint64_t symbols = 0;     // sum of raw_size over all frames
    std::uint64_t bytes_out = 0;   // sum of raw_size over frames decoded ok
    std::uint64_t failed_frames = 0;
    std::uint32_t first_failed_frame = kNoFailedFrame;
    RansStatus first_failed_status = RansStatus::kOk;
    RansStatus status = RansStatus::kOk;
};

// Decodes every LIT frame on the GPU and writes the output bytes into
// `output` at each frame's out_offset. The model rules are the encoder's;
// additionally every frame header must agree with `raw_size`, the lane lengths
// must sum to the payload size, the states must be in [1, 2^31) and
// out_offset + raw_size must fit `output`. The call synchronizes before
// returning.
[[nodiscard]] core::Result<RansDecodeLitStats, core::ResourceError> rans_decode_lit_frames(
    const RansLitModel& model,
    std::uint32_t lanes,
    std::span<const RansDecodeLitInput> frames,
    std::span<std::byte> output,
    Stream& stream);

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
