#pragma once

// Backend seam for the rANS entropy stage of DGLZ decoding.
//
// The decoder parses the payload header, the frequency tables and the frame
// directory, then packs the non-empty frames into one RansDecodeJob and hands
// it to a backend: the CPU implementation (make_cpu_rans_backend) or an
// adapter over an accelerator. This header only uses codec types; it never
// includes a CUDA header, so the codec layer stays buildable without a GPU
// toolchain.
//
// The CPU backend and an accelerated backend must produce byte-identical
// output for the same job: the job carries the serialised frames exactly as
// they appear in the payload.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

#include "digamma/codec/dglz/common.hpp"
#include "digamma/codec/rans/common.hpp"

namespace digamma::codec::dglz {

// One non-empty frame of one (stream, segment), already cross-checked with the
// directory. `frame` is the whole serialised frame:
//
//   u32 raw_size | u32 state[lanes] | u32 lane_len[lanes] | lane regions
//
// `out_offset` is the first output byte of this frame inside the block buffer:
// the streams are laid out one after another (stream 0 first) and the segments
// of a stream in segment order. It is u32 because DGLZ blocks address at most
// 2^32 - 1 raw token bytes; under the default 1 GiB block limit the raw total
// is at most 3 GiB (docs/DGLZ.md §12).
struct RansFrameJob {
    std::uint32_t stream = 0;
    std::uint32_t raw_size = 0;
    std::uint32_t out_offset = 0;
    std::span<const std::byte> frame;
};

// Every frame of one block plus the models they share.
struct RansDecodeJob {
    std::uint32_t lanes = 0;
    // One table per stream (six). Streams without symbols keep a zero table.
    std::span<const rans::FrequencyTable> tables;
    std::span<const RansFrameJob> frames;
    std::uint64_t total_raw = 0;  // sum of the frames' raw_size
};

enum class RansBackendError : std::uint8_t {
    kOk = 0,
    kDeclined = 1,     // the backend does not take this job (size, unsupported)
    kDeviceError = 2,  // a device-side failure
    kOutOfMemory = 3,  // a device or staging allocation failed
};

// Result of one decode() call. `status` carries the data status when
// `error == kOk` (kOk, or a payload error such as kTruncated / kCorrupt).
// Any other error lets the caller fall back to the CPU backend.
struct RansDecodeOutcome {
    RansBackendError error = RansBackendError::kOk;
    Status status = Status::kOk;
};

// Counters of one backend. `take_metrics()` returns them and resets them.
struct RansBackendMetrics {
    std::uint64_t calls = 0;
    std::uint64_t accelerated_calls = 0;
    std::uint64_t frames = 0;
    std::uint64_t raw_bytes = 0;
    std::uint64_t h2d_ns = 0;     // host to device transfer time
    std::uint64_t kernel_ns = 0;  // device kernel time
    std::uint64_t d2h_ns = 0;     // device to host transfer time
};

class RansBackend {
public:
    RansBackend() = default;
    RansBackend(const RansBackend&) = delete;
    RansBackend& operator=(const RansBackend&) = delete;
    virtual ~RansBackend() = default;

    [[nodiscard]] virtual const char* name() const noexcept = 0;

    // Decodes every frame of the job into `out`, which has exactly
    // job.total_raw bytes. Never writes outside it. Implementations must not
    // throw: the DGLZ decoder guards the call, treats an escaping exception as
    // a backend failure and redoes the block on the CPU backend.
    [[nodiscard]] virtual RansDecodeOutcome decode(const RansDecodeJob& job,
                                                   std::span<std::byte> out) = 0;

    // Returns the metrics collected since the last call and resets them.
    [[nodiscard]] virtual RansBackendMetrics take_metrics() noexcept = 0;
};

// The reference backend: the same read_frame + rANS decode loop as DGLZ v1.
[[nodiscard]] std::unique_ptr<RansBackend> make_cpu_rans_backend();

}  // namespace digamma::codec::dglz
