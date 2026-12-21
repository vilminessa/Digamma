// GPU rANS decoder kernel: one CTA decodes frames of one frequency table.
//
// Mapping (per agreed design): thread = lane, so a warp covers 32/lanes frames
// at a time. The 16 KiB decode LUT is built in shared memory from the 256
// frequencies; the state arithmetic matches the CPU decoder exactly.

#include <cstdint>

#include <cuda_runtime.h>

#include "rans_internal.hpp"

namespace digamma::cuda::detail {
namespace {

constexpr std::uint32_t kScaleBits = 12;
constexpr std::uint32_t kScale = 1u << kScaleBits;  // M = 4096
constexpr std::uint32_t kScaleMask = kScale - 1;
constexpr std::uint32_t kLowerBound = 1u << 23;  // L
constexpr std::uint32_t kStateLimit = kLowerBound << 8;
// The second launch bound caps registers at ~40 for full thread occupancy;
// residency is still limited by the 17 KiB of shared memory.
template <int Threads>
__global__ __launch_bounds__(Threads, 1536 / Threads) void rans_decode_kernel(
    const std::uint16_t* __restrict__ freq,
    std::uint32_t lanes,
    const RansBlockDesc* __restrict__ blocks,
    const RansFrameDesc* __restrict__ frames,
    const std::uint32_t* __restrict__ header_arena,
    const std::uint8_t* __restrict__ payload_arena,
    std::uint8_t* __restrict__ output,
    std::uint8_t* __restrict__ statuses) {
    // --- Decode LUT: cum in shared, then every slot filled in parallel. -----
    const RansBlockDesc block = blocks[blockIdx.x];
    const std::uint16_t* const table_freq = freq + block.table_index * 256u;
    __shared__ std::uint32_t lut[kScale];  // 16 KiB
    __shared__ std::uint32_t cum[256];
    if (threadIdx.x == 0) {
        std::uint32_t running = 0;
        for (int symbol = 0; symbol < 256; ++symbol) {
            cum[symbol] = running;
            running += static_cast<std::uint32_t>(table_freq[symbol]);
        }
    }
    __syncthreads();
    for (int symbol = threadIdx.x; symbol < 256; symbol += Threads) {
        const std::uint32_t f = table_freq[symbol];
        if (f == 0) {
            continue;
        }
        const std::uint32_t base = cum[symbol];
        const std::uint32_t packed =
            (static_cast<std::uint32_t>(symbol) << 24) | ((f - 1) << kScaleBits) | base;
        for (std::uint32_t offset = 0; offset < f; ++offset) {
            lut[base + offset] = packed;
        }
    }
    __syncthreads();

    // --- Frame mapping: thread = lane, warp_lane / lanes = frame slot. ------
    const std::uint32_t warp_lane = static_cast<std::uint32_t>(threadIdx.x) & 31u;
    const std::uint32_t warp_id = static_cast<std::uint32_t>(threadIdx.x) >> 5u;
    const std::uint32_t lane = warp_lane % lanes;
    const std::uint32_t slot = warp_lane / lanes;
    const std::uint32_t frames_per_warp = 32u / lanes;
    const std::uint32_t local = warp_id * frames_per_warp + slot;
    const bool active = slot < frames_per_warp && local < block.frame_count;
    const std::uint32_t frame = block.frame_base + local;

    RansFrameDesc desc{};
    std::uint32_t state = 0;
    std::uint32_t lane_len = 0;
    if (active) {
        desc = frames[frame];
        const std::uint32_t* header = header_arena + desc.header_offset / 4u;
        state = header[1u + lane];
        lane_len = header[1u + lanes + lane];
    }

    // Exclusive prefix of the lane lengths inside this frame's group:
    // inclusive scan by shuffles, then subtract the thread's own length.
    // Warp-wide on purpose: the shuffles run for every thread (inactive
    // threads contribute zero) because a mask naming absent threads deadlocks.
    std::uint32_t scan = lane_len;
    for (std::uint32_t delta = 1; delta < lanes; delta <<= 1) {
        const std::uint32_t other = __shfl_up_sync(0xffffffffu, scan, delta);
        if (lane >= delta) {
            scan += other;
        }
    }
    const std::uint32_t prefix = scan - lane_len;

    bool truncated = false;
    bool corrupt = false;
    if (active) {
        const std::uint8_t* cursor = payload_arena + desc.payload_offset + prefix;
        const std::uint8_t* const end = cursor + lane_len;

        std::uint32_t x = state;
        // A state the CPU decoder rejects as invalid is reported as corrupt;
        // decoding is skipped so it cannot masquerade as truncated later.
        const bool state_valid = x != 0 && x < kStateLimit;
        if (!state_valid) {
            corrupt = true;
        }

        const std::uint32_t raw_size = desc.raw_size;
        // u64 arithmetic: raw_size - lane + lanes - 1 overflows u32 at the top.
        const std::uint32_t symbols =
            raw_size > lane ? static_cast<std::uint32_t>(
                                  (static_cast<std::uint64_t>(raw_size) - lane + lanes - 1u) /
                                  lanes)
                            : 0u;
        std::uint8_t* out = output + desc.out_offset + lane;
        for (std::uint32_t index = 0; state_valid && index < symbols; ++index) {
            const std::uint32_t slot_index = x & kScaleMask;
            const std::uint32_t entry = lut[slot_index];
            out[index * lanes] = static_cast<std::uint8_t>(entry >> 24);
            x = (((entry >> kScaleBits) & kScaleMask) + 1u) * (x >> kScaleBits) + slot_index -
                (entry & kScaleMask);

            // At most two renormalisation bytes when the state is at least L
            // before a step (M is 12 bits, L is 2^23). Predicated, no divergent
            // branch in the common case.
#pragma unroll
            for (int iteration = 0; iteration < 2; ++iteration) {
                const bool needs = x < kLowerBound;
                const bool has = cursor < end;
                const std::uint32_t byte =
                    has ? static_cast<std::uint32_t>(__ldg(cursor)) : std::uint32_t{0};
                x = needs ? ((x << 8) | byte) : x;
                cursor += (needs && has) ? 1 : 0;
                truncated = truncated || (needs && !has);
            }
            // Slow path for a state below L (the CPU decoder's unbounded while):
            // keep pulling bytes until the state is normalised, bounded by the
            // lane region. The encoder never produces such states, but a
            // hand-built or corrupted frame may, and the CPU accepts them.
            if (!truncated) {
                while (x < kLowerBound && cursor < end) {
                    x = (x << 8) | static_cast<std::uint32_t>(__ldg(cursor));
                    ++cursor;
                }
                truncated = x < kLowerBound;
            }
        }

        if (state_valid && !truncated && (x != kLowerBound || cursor != end)) {
            corrupt = true;  // final state or byte position mismatch, as in CPU
        }
    }

    // --- Aggregate the status of each frame across its lanes. --------------
    const unsigned truncated_bits = __ballot_sync(0xffffffffu, truncated);
    const unsigned corrupt_bits = __ballot_sync(0xffffffffu, corrupt);
    if (lane == 0 && active) {
        const unsigned group_width = lanes == 32u ? 0xffffffffu : ((1u << lanes) - 1u);
        const unsigned group_mask = group_width << (slot * lanes);
        unsigned status = 0;
        if ((truncated_bits & group_mask) != 0) {
            status = 1;  // truncated wins over corrupt
        } else if ((corrupt_bits & group_mask) != 0) {
            status = 2;
        }
        statuses[desc.frame_index] = static_cast<std::uint8_t>(status);
    }
}

template <int Threads>
cudaError_t launch_decode(const RansLaunchArgs& args) {
    rans_decode_kernel<Threads><<<args.block_count, Threads, 0, args.stream>>>(
        args.freq, args.lanes, args.blocks, args.frames, args.header_arena, args.payload_arena,
        args.output, args.statuses);
    return cudaGetLastError();
}

}  // namespace

cudaError_t rans_decode_launch(const RansLaunchArgs& args) {
    if (args.block_count == 0) {
        return cudaSuccess;  // nothing to launch; the host already handles this
    }
    switch (args.block_size) {
        case 128:
            return launch_decode<128>(args);
        case 512:
            return launch_decode<512>(args);
        default:
            return launch_decode<256>(args);
    }
}

}  // namespace digamma::cuda::detail
