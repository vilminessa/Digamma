// GPU rANS encoder kernel: same mapping as the decoder (thread = lane, warp
// covers 32/lanes frames). The lane regions are written backwards, so the
// encode runs twice per frame: pass 0 computes the per-lane region lengths and
// the final states, pass 1 repeats the arithmetic and writes the bytes into
// their final positions.

#include <cstdint>

#include <cuda_runtime.h>

#include "rans_internal.hpp"

namespace digamma::cuda::detail {
namespace {

constexpr std::uint32_t kScaleBits = 12;
constexpr std::uint32_t kScale = 1u << kScaleBits;  // M = 4096
constexpr std::uint32_t kLowerBound = 1u << 23;     // L
// Smallest state that must be renormalised before a step, divided by freq:
// (L >> scale_bits) << 8 = 2^19.
constexpr std::uint32_t kRenormBase = (kLowerBound >> kScaleBits) << 8;
// The second launch bound caps registers at 40 (measured, 12 bytes of spills):
// the encoder is latency-bound, so full occupancy is worth more than the
// spills. With only the thread count ptxas takes 48-53 registers and measured
// slightly slower.
template <int Threads>
__global__ __launch_bounds__(Threads, 1536 / Threads) void rans_encode_kernel(
    const std::uint16_t* __restrict__ freq,
    const std::uint32_t* __restrict__ magic,
    std::uint32_t lanes,
    const RansBlockDesc* __restrict__ blocks,
    const RansEncodeDesc* __restrict__ frames,
    const std::uint8_t* __restrict__ symbols,
    std::uint8_t* __restrict__ payload,
    std::uint32_t* __restrict__ states,
    std::uint32_t* __restrict__ lengths,
    std::uint32_t* __restrict__ error) {
    // --- Model in shared memory: frequencies, reciprocals, prefix sums. -----
    const RansBlockDesc block = blocks[blockIdx.x];
    const std::uint16_t* const table_freq = freq + block.table_index * 256u;
    const std::uint32_t* const table_magic = magic + block.table_index * 256u;
    __shared__ std::uint16_t shared_freq[256];
    __shared__ std::uint32_t shared_magic[256];
    __shared__ std::uint32_t shared_cum[256];
    for (int symbol = threadIdx.x; symbol < 256; symbol += Threads) {
        shared_freq[symbol] = table_freq[symbol];
        shared_magic[symbol] = table_magic[symbol];
    }
    if (threadIdx.x == 0) {
        std::uint32_t running = 0;
        for (int symbol = 0; symbol < 256; ++symbol) {
            shared_cum[symbol] = running;
            running += static_cast<std::uint32_t>(table_freq[symbol]);
        }
    }
    __syncthreads();

    // --- Frame mapping, identical to the decoder. ---------------------------
    const std::uint32_t warp_lane = static_cast<std::uint32_t>(threadIdx.x) & 31u;
    const std::uint32_t warp_id = static_cast<std::uint32_t>(threadIdx.x) >> 5u;
    const std::uint32_t lane = warp_lane % lanes;
    const std::uint32_t slot = warp_lane / lanes;
    const std::uint32_t frames_per_warp = 32u / lanes;
    const std::uint32_t local = warp_id * frames_per_warp + slot;
    const bool active = slot < frames_per_warp && local < block.frame_count;
    const std::uint32_t frame = block.frame_base + local;

    RansEncodeDesc desc{};
    if (active) {
        desc = frames[frame];
    }

    const std::uint32_t header_stride = 4u + 8u * lanes;
    std::uint32_t length = 0;      // bytes emitted by this lane
    std::uint32_t prefix = 0;      // start of this lane's region
    std::uint32_t final_state = 0; // state stored in the header

#pragma unroll
    for (int pass = 0; pass < 2; ++pass) {
        std::uint32_t x = kLowerBound;
        std::uint8_t* region = nullptr;
        std::uint8_t* region_start = nullptr;
        if (pass == 1 && active) {
            region_start = payload + desc.out_offset + header_stride + prefix;
            region = region_start + length;
        }
        if (active) {
            // u64 arithmetic: raw_size - lane + lanes - 1 overflows u32 at the top.
            const std::uint32_t count =
                desc.raw_size > lane
                    ? static_cast<std::uint32_t>((static_cast<std::uint64_t>(desc.raw_size) -
                                                  lane + lanes - 1u) /
                                                 lanes)
                    : 0u;
            // Walk the frame backwards; symbol index of step k is lane + N*k.
            for (std::uint32_t step = count; step-- > 0;) {
                const std::uint32_t symbol = symbols[desc.symbol_offset + lane + lanes * step];
                const std::uint32_t f = shared_freq[symbol];
                if (f == 0) {
                    atomicOr(error, 1u);  // the CPU encoder rejects this as invalid
                    continue;
                }
                const std::uint32_t limit = kRenormBase * f;
                while (x >= limit) {
                    if (pass == 1) {
                        *--region = static_cast<std::uint8_t>(x & 0xFFu);
                    }
                    x >>= 8;
                    if (pass == 0) {
                        ++length;
                    }
                }
                // Exact division by f with the precomputed reciprocal.
                std::uint32_t quotient = 0;
                std::uint32_t remainder = 0;
                if (f == 1) {
                    quotient = x;  // no magic value for divisor 1
                } else {
                    quotient = __umulhi(x, shared_magic[symbol]);
                    remainder = x - quotient * f;
                    if (remainder >= f) {
                        --quotient;
                        remainder += f;
                    }
                }
                x = quotient * kScale + remainder + shared_cum[symbol];
            }
        }

        if (pass == 0) {
            final_state = x;
            // Exclusive prefix of the lengths inside this frame's group. Warp
            // wide on purpose: every thread takes part in the shuffles.
            std::uint32_t scan = length;
            for (std::uint32_t delta = 1; delta < lanes; delta <<= 1) {
                const std::uint32_t other = __shfl_up_sync(0xffffffffu, scan, delta);
                if (lane >= delta) {
                    scan += other;
                }
            }
            prefix = scan - length;
            if (active) {
                states[desc.frame_index * lanes + lane] = final_state;
                lengths[desc.frame_index * lanes + lane] = length;
            }
        } else {
            if (x != final_state) {
                atomicOr(error, 2u);  // the two passes disagree
            }
            if (active && region != region_start) {
                atomicOr(error, 4u);  // written bytes do not match the length
            }
        }
    }
}

template <int Threads>
cudaError_t launch_encode(const RansEncodeLaunchArgs& args) {
    rans_encode_kernel<Threads><<<args.block_count, Threads, 0, args.stream>>>(
        args.freq, args.magic, args.lanes, args.blocks, args.frames, args.symbols, args.payload,
        args.states, args.lengths, args.error);
    return cudaGetLastError();
}

}  // namespace

cudaError_t rans_encode_launch(const RansEncodeLaunchArgs& args) {
    if (args.block_count == 0) {
        return cudaSuccess;  // nothing to launch; the host already handles this
    }
    switch (args.block_size) {
        case 128:
            return launch_encode<128>(args);
        case 512:
            return launch_encode<512>(args);
        default:
            return launch_encode<256>(args);
    }
}

}  // namespace digamma::cuda::detail
