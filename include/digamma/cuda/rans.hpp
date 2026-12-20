#pragma once

// GPU rANS decoder for DGLZ v1 substream frames. Only available in a CUDA
// build (DIGAMMA_WITH_CUDA=ON).
//
// A frame is the serialised rANS substream `raw_size u32 | state[N] u32 |
// lane_len[N] u32 | payload`, where the payload is the concatenation of the
// per-lane renormalisation regions in lane order and symbol i belongs to lane
// i mod N. The decoder is the same arithmetic as the CPU one in
// digamma::codec::rans::decode, with the production parameters M = 2^12 and
// L = 2^23.

#include <cstddef>
#include <cstdint>
#include <span>

#include "digamma/config.hpp"

#if DIGAMMA_HAS_CUDA

#include "digamma/cuda/buffer.hpp"
#include "digamma/core/errors.hpp"
#include "digamma/core/resources.hpp"

namespace digamma::cuda {

// One frame handed to the decoder. `header` is the first 4 + 8*lanes bytes of
// the serialised frame (raw_size, states, lane lengths); `payload` is the
// concatenated lane regions. `out_offset` is the frame's byte offset in the
// output buffer.
struct RansFrameView {
    std::span<const std::byte> header;
    std::span<const std::byte> payload;
    std::uint32_t raw_size = 0;
    std::uint32_t out_offset = 0;
};

// Per-frame status produced on the device. The device has no separate
// "invalid" code: states the CPU decoder rejects as invalid are reported as
// kCorrupt.
enum class RansStatus : std::uint8_t {
    kOk = 0,
    kTruncated = 1,
    kCorrupt = 2,
};

[[nodiscard]] const char* to_string(RansStatus status) noexcept;

// Aggregate result of one rans_decode_frames() call.
struct RansDecodeStats {
    std::uint64_t frames = 0;       // frames in the batch
    std::uint64_t symbols = 0;      // sum of raw_size over all frames
    std::uint64_t bytes_out = 0;    // sum of raw_size over frames decoded ok
    std::uint64_t failed_frames = 0;
    // Worst frame status: kTruncated wins over kCorrupt, matching the CPU
    // decoder, which reports truncation as soon as a lane runs out.
    RansStatus status = RansStatus::kOk;
};

// Decodes every frame on the GPU and writes the output bytes into `output`.
//
// The frequency table must sum to M = 4096 and `lanes` must be 1..32. Each
// header must hold at least 4 + 8*lanes bytes whose raw_size matches
// `RansFrameView::raw_size`, and the sum of its lane lengths must equal the
// payload size. The raw sizes must add up to `output.size()` and the frames
// must not overlap. Frames are decoded in parallel; `stream` orders the
// transfers and the kernel launch, and the call synchronizes before
// returning.
//
// ResourceError covers argument and runtime failures only. A frame that fails
// to decode (truncated or corrupt) is reported in the returned stats; the
// contents of `output` are unspecified in that case.
[[nodiscard]] core::Result<RansDecodeStats, core::ResourceError> rans_decode_frames(
    const std::uint16_t freq[256],
    std::uint32_t lanes,
    std::span<const RansFrameView> frames,
    std::span<std::byte> output,
    Stream& stream);

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
