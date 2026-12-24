// GPU context-modelled LIT rANS encoder kernel (DGLZ2 literal stream).
//
// The LIT model selects the frequency table per symbol: the context is the
// high ctx_bits bits of the previous literal, reset to 0 at the segment start.
// The mapping is the plain encoder's (thread = lane, a warp covers 32/lanes
// frames, the lane regions are written backwards in a second pass), but the
// model is kept compact in shared memory (freq, magic and cum per context)
// instead of copying 8 x 16 KiB packed decode LUTs.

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
constexpr int kMaxContexts = 8;  // lit_ctx_bits <= 3

template <int Threads>
__global__ __launch_bounds__(Threads) void rans_encode_lit_kernel(
    const std::uint16_t* __restrict__ tables,
    std::uint8_t ctx_bits,
    std::uint8_t presence,
    std::uint32_t lanes,
    const RansBlockDesc* __restrict__ blocks,
    const RansEncodeDesc* __restrict__ frames,
    const std::uint8_t* __restrict__ symbols,
    std::uint8_t* __restrict__ payload,
    std::uint32_t* __restrict__ states,
    std::uint32_t* __restrict__ lengths,
    std::uint32_t* __restrict__ error) {
    const RansBlockDesc block = blocks[blockIdx.x];

    // --- Model in shared memory: one row per context. ----------------------
    // The tables of the present contexts are packed in increasing c order, so
    // context c owns row popcount(presence & ((1 << c) - 1)). Absent contexts
    // keep a zero row; they are only read after the presence check.
    const int context_count = 1 << ctx_bits;
    __shared__ std::uint16_t shared_freq[kMaxContexts][256];
    __shared__ std::uint32_t shared_magic[kMaxContexts][256];
    __shared__ std::uint16_t shared_cum[kMaxContexts][256];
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
        // magic = floor(2^32 / freq) here, one less than the CPU encoder's
        // reciprocal (it caches floor + 1 and corrects the estimate downward).
        // With the truncated magic the estimate is at most one too small, so
        // the step below corrects it upward. freq 1 has no 32-bit magic (2^32)
        // and is special-cased there.
        shared_magic[context][symbol] =
            frequency > 1 ? static_cast<std::uint32_t>((1ull << 32) / frequency) : 0u;
    }
    __syncthreads();  // the prefix sums below read the frequencies of other threads
    if (threadIdx.x < static_cast<unsigned>(context_count)) {
        const int context = static_cast<int>(threadIdx.x);
        std::uint32_t running = 0;
        for (int symbol = 0; symbol < 256; ++symbol) {
            shared_cum[context][symbol] = static_cast<std::uint16_t>(running);
            running += shared_freq[context][symbol];
        }
    }
    __syncthreads();

    // --- Frame mapping, identical to the plain encoder. ---------------------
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
    std::uint32_t length = 0;       // bytes emitted by this lane
    std::uint32_t prefix = 0;       // start of this lane's region
    std::uint32_t final_state = 0;  // state stored in the header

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
                const std::uint32_t index = lane + lanes * step;
                const std::uint32_t symbol = symbols[desc.symbol_offset + index];
                const std::uint32_t previous =
                    index == 0 ? 0u : static_cast<std::uint32_t>(
                                          symbols[desc.symbol_offset + index - 1]);
                // The segment start has context 0; ctx_bits 0 shifts out to 0.
                const std::uint32_t context = previous >> (8u - ctx_bits);
                const std::uint32_t f = shared_freq[context][symbol];
                if (((static_cast<unsigned>(presence) >> context) & 1u) == 0u || f == 0u) {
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
                // magic is floor(2^32 / f) (as cached by the CPU LIT encoder),
                // so the estimate is at most one too small: correct upwards.
                std::uint32_t quotient = 0;
                std::uint32_t remainder = 0;
                if (f == 1) {
                    quotient = x;  // no magic value for divisor 1
                } else {
                    quotient = __umulhi(x, shared_magic[context][symbol]);
                    remainder = x - quotient * f;
                    if (remainder >= f) {
                        ++quotient;
                        remainder -= f;
                    }
                }
                x = quotient * kScale + remainder + shared_cum[context][symbol];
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
cudaError_t launch_encode_lit(const RansEncodeLitLaunchArgs& args) {
    rans_encode_lit_kernel<Threads><<<args.block_count, Threads, 0, args.stream>>>(
        args.freq, args.ctx_bits, args.presence, args.lanes, args.blocks, args.frames,
        args.symbols, args.payload, args.states, args.lengths, args.error);
    return cudaGetLastError();
}

}  // namespace

cudaError_t rans_encode_lit_launch(const RansEncodeLitLaunchArgs& args) {
    if (args.block_count == 0) {
        return cudaSuccess;  // nothing to launch; the host already handles this
    }
    switch (args.block_size) {
        case 128:
            return launch_encode_lit<128>(args);
        case 512:
            return launch_encode_lit<512>(args);
        default:
            return launch_encode_lit<256>(args);
    }
}

}  // namespace digamma::cuda::detail
