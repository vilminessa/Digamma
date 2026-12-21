// GPU context-modelled LIT rANS decoder kernel (DGLZ2 literal stream).
//
// The context chain makes the lanes of one frame dependent: symbol i uses the
// table selected by symbol i-1. The chain is walked with a warp wavefront:
// inside one round of `lanes` symbols only the owning lane of the next index
// decodes, and it receives the previous symbol from its neighbour through
// __shfl_sync (lane 0 takes it from the last lane of the previous round).
// Correctness first: the wavefront does not overlap the chains of different
// rounds; the arithmetic matches the CPU decoder exactly.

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
constexpr int kMaxContexts = 8;                   // lit_ctx_bits <= 3
constexpr std::uint32_t kNoErrorIndex = 0xFFFFFFFFu;

template <int Threads>
__global__ __launch_bounds__(Threads) void rans_decode_lit_kernel(
    const std::uint16_t* __restrict__ tables,
    std::uint8_t ctx_bits,
    std::uint8_t presence,
    std::uint32_t lanes,
    const RansBlockDesc* __restrict__ blocks,
    const RansFrameDesc* __restrict__ frames,
    const std::uint32_t* __restrict__ header_arena,
    const std::uint8_t* __restrict__ payload_arena,
    std::uint8_t* __restrict__ output,
    std::uint8_t* __restrict__ statuses) {
    const RansBlockDesc block = blocks[blockIdx.x];

    // --- Compact model in shared memory: freq and prefix sums per context. -
    // No packed 16 KiB LUT per context (8 contexts would not fit): the symbol
    // of a slot is found by binary search over the prefix sums instead.
    const int context_count = 1 << ctx_bits;
    __shared__ std::uint16_t shared_freq[kMaxContexts][256];
    __shared__ std::uint16_t shared_cum[kMaxContexts][257];  // cum[256] = M
    // Coarse search table: coarse[c][b] is the largest symbol with
    // cum[s] <= b * 4, so one lookup plus a short forward refine replaces the
    // eight-step binary search on the sequential chain (1024 buckets: measured
    // faster than 256, and the u16 table keeps the CTA shared footprint at
    // ~24 KiB so two CTAs still fit per SM).
    __shared__ std::uint16_t shared_coarse[kMaxContexts][1024];
    for (int entry = threadIdx.x; entry < context_count * 256; entry += Threads) {
        const int context = entry >> 8;
        const int symbol = entry & 255;
        std::uint16_t frequency = 0;
        if ((static_cast<unsigned>(presence) >> context) & 1u) {
            const int row =
                __popc(static_cast<unsigned>(presence) & ((1u << context) - 1u));
            frequency = tables[row * 256 + symbol];
        }
        shared_freq[context][symbol] = frequency;
    }
    __syncthreads();  // the prefix sums below read the frequencies of other threads
    if (threadIdx.x < static_cast<unsigned>(context_count)) {
        const int context = static_cast<int>(threadIdx.x);
        std::uint32_t running = 0;
        for (int symbol = 0; symbol < 256; ++symbol) {
            shared_cum[context][symbol] = static_cast<std::uint16_t>(running);
            running += shared_freq[context][symbol];
        }
        shared_cum[context][256] = static_cast<std::uint16_t>(running);
        std::uint32_t coarse_symbol = 0;
        for (int bucket = 0; bucket < 1024; ++bucket) {
            const std::uint32_t target = static_cast<std::uint32_t>(bucket) << 2;
            while (coarse_symbol + 1 < 256 &&
                   shared_cum[context][coarse_symbol + 1] <= target) {
                ++coarse_symbol;
            }
            shared_coarse[context][bucket] = static_cast<std::uint16_t>(coarse_symbol);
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
    const std::uint32_t group_base = warp_lane - lane;

    RansFrameDesc desc{};
    std::uint32_t x = 0;
    std::uint32_t lane_len = 0;
    if (active) {
        desc = frames[frame];
        const std::uint32_t* header = header_arena + desc.header_offset / 4u;
        x = header[1u + lane];
        lane_len = header[1u + lanes + lane];
    }

    // Exclusive prefix of the lane lengths inside this frame's group.
    std::uint32_t scan = lane_len;
    for (std::uint32_t delta = 1; delta < lanes; delta <<= 1) {
        const std::uint32_t other = __shfl_up_sync(0xffffffffu, scan, delta);
        if (lane >= delta) {
            scan += other;
        }
    }
    const std::uint32_t prefix = scan - lane_len;

    const std::uint8_t* cursor = nullptr;
    const std::uint8_t* end = nullptr;
    if (active) {
        cursor = payload_arena + desc.payload_offset + prefix;
        end = cursor + lane_len;
    }

    // The state is validated on the host; keep the kernel honest on a bad one.
    std::uint32_t error_index = kNoErrorIndex;
    std::uint32_t error_status = 0;
    if (active && (x == 0 || x >= kStateLimit)) {
        error_index = 0;
        error_status = 2;  // corrupt, as the CPU decoder's kInvalid maps on the device
    }

    const std::uint32_t raw_size = desc.raw_size;
    // The round loop is warp-uniform (the frames of a warp may differ in size),
    // so every shuffle below runs with all threads.
    std::uint32_t warp_rounds =
        active ? (raw_size + lanes - 1u) / lanes : 0u;
    for (std::uint32_t delta = 16; delta >= 1; delta >>= 1) {
        warp_rounds = max(warp_rounds, __shfl_xor_sync(0xffffffffu, warp_rounds, delta));
    }

    std::uint32_t last = 0;  // last symbol this thread decoded (chain value)
    for (std::uint32_t round = 0; round < warp_rounds; ++round) {
        const std::uint32_t round_base = round * lanes;
        for (std::uint32_t step = 0; step < lanes; ++step) {
            // The previous index of the chain belongs to lane step-1, or to the
            // last lane of the previous round for step 0 (the carry).
            const std::uint32_t source = group_base + (step == 0 ? lanes - 1u : step - 1u);
            const std::uint32_t previous = __shfl_sync(0xffffffffu, last, source);
            const std::uint64_t index64 = static_cast<std::uint64_t>(round_base) + step;
            if (!active || lane != step || index64 >= raw_size || error_index != kNoErrorIndex) {
                continue;  // no shuffle inside this branch
            }
            const std::uint32_t index = static_cast<std::uint32_t>(index64);
            const std::uint32_t context = previous >> (8u - ctx_bits);
            if (((static_cast<unsigned>(presence) >> context) & 1u) == 0u) {
                // A selected context without a table is kCorrupt on the CPU.
                error_index = index;
                error_status = 2;
                continue;
            }

            const std::uint32_t slot = x & kScaleMask;
            const std::uint16_t* cum = shared_cum[context];
            // Smallest symbol with cum[s] <= slot < cum[s + 1]; zero-frequency
            // symbols are skipped because their cum does not advance. The
            // coarse table already lands at or before that symbol.
            std::uint32_t symbol = shared_coarse[context][slot >> 2];
            while (cum[symbol + 1] <= slot) {
                ++symbol;
            }
            const std::uint32_t f = shared_freq[context][symbol];
            x = f * (x >> kScaleBits) + slot - cum[symbol];
            output[desc.out_offset + index] = static_cast<std::uint8_t>(symbol);
            last = symbol;

            bool truncated = false;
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
            // Slow path for a state below L (the CPU decoder's unbounded while).
            if (!truncated) {
                while (x < kLowerBound && cursor < end) {
                    x = (x << 8) | static_cast<std::uint32_t>(__ldg(cursor));
                    ++cursor;
                }
                truncated = x < kLowerBound;
            }
            if (truncated) {
                error_index = index;
                error_status = 1;
            }
        }
    }

    // Final state and byte position, as the CPU decoder checks them after the
    // last symbol. The index raw_size sorts after every real symbol error.
    if (active && error_index == kNoErrorIndex && (x != kLowerBound || cursor != end)) {
        error_index = raw_size;
        error_status = 2;
    }

    // --- Aggregate by the lowest failed symbol index, like the CPU order. --
    std::uint32_t best_index = error_index;
    std::uint32_t best_status = error_status;
    for (std::uint32_t delta = 1; delta < lanes; delta <<= 1) {
        const std::uint32_t other_index = __shfl_down_sync(0xffffffffu, best_index, delta);
        const std::uint32_t other_status = __shfl_down_sync(0xffffffffu, best_status, delta);
        if (lane + delta < lanes && other_index < best_index) {
            best_index = other_index;
            best_status = other_status;
        }
    }
    if (lane == 0 && active) {
        statuses[desc.frame_index] = static_cast<std::uint8_t>(best_status);
    }
}

template <int Threads>
cudaError_t launch_decode_lit(const RansDecodeLitLaunchArgs& args) {
    rans_decode_lit_kernel<Threads><<<args.block_count, Threads, 0, args.stream>>>(
        args.freq, args.ctx_bits, args.presence, args.lanes, args.blocks, args.frames,
        args.header_arena, args.payload_arena, args.output, args.statuses);
    return cudaGetLastError();
}

}  // namespace

cudaError_t rans_decode_lit_launch(const RansDecodeLitLaunchArgs& args) {
    if (args.block_count == 0) {
        return cudaSuccess;  // nothing to launch; the host already handles this
    }
    switch (args.block_size) {
        case 128:
            return launch_decode_lit<128>(args);
        case 512:
            return launch_decode_lit<512>(args);
        default:
            return launch_decode_lit<256>(args);
    }
}

}  // namespace digamma::cuda::detail
