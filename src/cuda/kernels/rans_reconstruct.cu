// GPU LZ reconstruction of a DGLZ2 block (M4a).
//
// One CTA per block. Thread 0 walks the token streams exactly like the CPU
// reconstruct_into_impl (LL/ML values, REP/MTF, distances, bounds checks) and
// publishes one command at a time in shared memory; the whole CTA then performs
// the copy - literal runs directly, matches with the CPU's doubling scheme -
// so the sequential part stays in one thread while the bulk copy is parallel.
// A failed token records the first (lowest) failing position; the block status
// is kCorrupt.

#include <cstdint>

#include <cuda_runtime.h>

#include "rans_internal.hpp"

namespace digamma::cuda::detail {
namespace {

constexpr std::uint32_t kMinMatch = 3;
constexpr std::uint32_t kRepCount = 4;
constexpr std::uint32_t kStreamCount = 8;
constexpr std::uint8_t kStatusOk = 0;
constexpr std::uint8_t kStatusCorrupt = 3;  // codec::Status::kCorrupt

constexpr std::uint32_t kLitStream = 0;
constexpr std::uint32_t kLlStream = 1;
constexpr std::uint32_t kMlStream = 2;
constexpr std::uint32_t kD0Stream = 3;
constexpr std::uint32_t kD1Stream = 4;
constexpr std::uint32_t kD2Stream = 5;
constexpr std::uint32_t kRepStream = 6;

// Sequential cursor of one token stream (thread 0 only).
struct StreamCursor {
    const std::uint8_t* data = nullptr;
    std::uint32_t size = 0;
    std::uint32_t cursor = 0;

    [[nodiscard]] __device__ bool read_byte(std::uint8_t& out) noexcept {
        if (cursor >= size) {
            return false;
        }
        out = data[cursor++];
        return true;
    }

    [[nodiscard]] __device__ bool exhausted() const noexcept { return cursor == size; }
};

// LL/ML value: a byte below 255, or 0xFF followed by the canonical LEB128 of
// (value - 255). Mirrors lz::decode_uleb128 (5 bytes max, canonical, u32).
[[nodiscard]] __device__ bool read_value(StreamCursor& stream, std::uint32_t& value) noexcept {
    std::uint8_t first = 0;
    if (!stream.read_byte(first)) {
        return false;
    }
    if (first < 255) {
        value = first;
        return true;
    }
    std::uint32_t result = 0;
    for (std::uint32_t index = 0; index < 5; ++index) {
        std::uint8_t byte = 0;
        if (!stream.read_byte(byte)) {
            return false;
        }
        if (index == 4) {
            if ((byte & 0x80u) != 0) {
                return false;  // a 6th byte would be needed
            }
            if ((byte & 0x70u) != 0) {
                return false;  // bits above bit 31
            }
        }
        result |= static_cast<std::uint32_t>(byte & 0x7Fu) << (7 * index);
        if ((byte & 0x80u) == 0) {
            if (index > 0 && byte == 0) {
                return false;  // redundant trailing zero: non-canonical
            }
            if (255ull + result > 0xFFFFFFFFull) {
                return false;
            }
            value = static_cast<std::uint32_t>(255ull + result);
            return true;
        }
    }
    return false;
}

template <int Threads>
__global__ __launch_bounds__(Threads) void rans_reconstruct_kernel(
    const RansReconstructBlock* __restrict__ blocks) {
    const RansReconstructBlock block = blocks[blockIdx.x];
    std::uint8_t* const output = block.output;
    const std::uint32_t raw_size = block.raw_size;

    // Command published by thread 0 for the whole CTA.
    __shared__ std::uint32_t s_position;
    __shared__ std::uint32_t s_literal_count;
    __shared__ std::uint32_t s_literal_cursor;
    __shared__ std::uint32_t s_match_length;
    __shared__ std::uint32_t s_match_distance;
    __shared__ std::uint32_t s_error_position;
    __shared__ std::uint32_t s_failed;
    __shared__ std::uint32_t s_done;
    __shared__ std::uint32_t s_has_match;

    if (threadIdx.x == 0) {
        s_failed = 0;
        s_error_position = 0;
    }
    __syncthreads();

    // Thread 0's sequential state: stream cursors, output position and the
    // four repeat distances in MTF order.
    StreamCursor streams[kStreamCount];
    for (std::uint32_t stream = 0; stream < kStreamCount; ++stream) {
        streams[stream].data = block.streams[stream];
        streams[stream].size = block.stream_sizes[stream];
    }
    std::uint32_t reps[kRepCount] = {1, 1, 1, 1};
    std::uint32_t position = 0;  // thread 0 only; the CTA follows the shared flags

    for (;;) {
        if (threadIdx.x == 0) {
            s_done = 0;
            s_failed = 0;
            s_has_match = 0;
            bool ok = true;
            std::uint32_t literal_count = 0;
            if (!read_value(streams[kLlStream], literal_count)) {
                ok = false;
            } else if (literal_count > raw_size - position) {
                ok = false;
            } else if (literal_count > streams[kLitStream].size -
                                           streams[kLitStream].cursor) {
                ok = false;  // the CPU read_bytes check
            } else {
                s_position = position;
                s_literal_count = literal_count;
                s_literal_cursor = streams[kLitStream].cursor;
                streams[kLitStream].cursor += literal_count;
                position += literal_count;
                if (position == raw_size) {
                    s_done = 1;  // the trailing literal run ended the block
                } else {
                    std::uint32_t matchlen_code = 0;
                    if (!read_value(streams[kMlStream], matchlen_code)) {
                        ok = false;
                    } else if (matchlen_code + kMinMatch > raw_size - position) {
                        ok = false;
                    } else {
                        std::uint32_t distance = 0;
                        if (block.rep != 0) {
                            std::uint8_t code = 0;
                            if (!streams[kRepStream].read_byte(code)) {
                                ok = false;
                            } else if (code < kRepCount) {
                                distance = reps[code];
                                const std::uint32_t chosen = reps[code];
                                for (std::uint32_t slot = code; slot > 0; --slot) {
                                    reps[slot] = reps[slot - 1];
                                }
                                reps[0] = chosen;
                            } else if (code == 4) {
                                std::uint8_t b0 = 0;
                                std::uint8_t b1 = 0;
                                std::uint8_t b2 = 0;
                                if (!streams[kD0Stream].read_byte(b0) ||
                                    !streams[kD1Stream].read_byte(b1) ||
                                    !streams[kD2Stream].read_byte(b2)) {
                                    ok = false;
                                } else {
                                    distance = (static_cast<std::uint32_t>(b0) |
                                                (static_cast<std::uint32_t>(b1) << 8) |
                                                (static_cast<std::uint32_t>(b2) << 16)) +
                                               1;
                                    for (std::uint32_t slot = kRepCount - 1; slot > 0; --slot) {
                                        reps[slot] = reps[slot - 1];
                                    }
                                    reps[0] = distance;
                                }
                            } else {
                                ok = false;
                            }
                        } else {
                            std::uint8_t b0 = 0;
                            std::uint8_t b1 = 0;
                            std::uint8_t b2 = 0;
                            if (!streams[kD0Stream].read_byte(b0) ||
                                !streams[kD1Stream].read_byte(b1) ||
                                !streams[kD2Stream].read_byte(b2)) {
                                ok = false;
                            } else {
                                distance = (static_cast<std::uint32_t>(b0) |
                                            (static_cast<std::uint32_t>(b1) << 8) |
                                            (static_cast<std::uint32_t>(b2) << 16)) +
                                           1;
                            }
                        }
                        if (ok) {
                            if (distance == 0 || distance > position ||
                                distance > block.window) {
                                ok = false;
                            } else {
                                s_match_length = matchlen_code + kMinMatch;
                                s_match_distance = distance;
                                s_has_match = 1;
                                position += s_match_length;
                                if (position >= raw_size) {
                                    s_done = 1;
                                }
                            }
                        }
                    }
                }
            }
            if (!ok) {
                s_failed = 1;
                s_error_position = position;  // first failure of the sequential chain
            }
        }
        __syncthreads();
        if (s_failed != 0) {
            break;
        }
        // Copy the literal run: every thread takes a slice.
        for (std::uint32_t index = threadIdx.x; index < s_literal_count;
             index += Threads) {
            output[s_position + index] = streams[kLitStream].data[s_literal_cursor + index];
        }
        __syncthreads();
        if (s_has_match == 0) {
            break;  // the trailing literal run ended the block
        }
        // Copy the match with the CPU's doubling scheme; thread 0 already
        // advanced its position past the match.
        const std::uint32_t match_position = s_position + s_literal_count;
        const std::uint32_t length = s_match_length;
        const std::uint32_t distance = s_match_distance;
        if (distance >= length) {
            for (std::uint32_t index = threadIdx.x; index < length; index += Threads) {
                output[match_position + index] = output[match_position - distance + index];
            }
            __syncthreads();
        } else {
            std::uint32_t written = distance;
            for (std::uint32_t index = threadIdx.x; index < written; index += Threads) {
                output[match_position + index] = output[match_position - distance + index];
            }
            __syncthreads();
            while (written < length) {
                const std::uint32_t remaining = length - written;
                const std::uint32_t chunk = written < remaining ? written : remaining;
                for (std::uint32_t index = threadIdx.x; index < chunk; index += Threads) {
                    output[match_position + written + index] = output[match_position + index];
                }
                written += chunk;
                __syncthreads();
            }
        }
        __syncthreads();  // the copies below read what the last chunk wrote
        if (s_done != 0) {
            break;
        }
    }

    if (threadIdx.x == 0) {
        bool ok = s_failed == 0;
        for (std::uint32_t stream = 0; stream < kStreamCount; ++stream) {
            if (!streams[stream].exhausted()) {
                ok = false;  // bytes left over: the CPU decoder reports kCorrupt
            }
        }
        block.status[0] = ok ? kStatusOk : kStatusCorrupt;
    }
}

template <int Threads>
cudaError_t launch_reconstruct(const RansReconstructLaunchArgs& args) {
    rans_reconstruct_kernel<Threads><<<args.block_count, Threads, 0, args.stream>>>(
        args.blocks);
    return cudaGetLastError();
}

}  // namespace

cudaError_t rans_reconstruct_launch(const RansReconstructLaunchArgs& args) {
    if (args.block_count == 0) {
        return cudaSuccess;  // nothing to launch; the host already handles this
    }
    switch (args.block_size) {
        case 128:
            return launch_reconstruct<128>(args);
        case 512:
            return launch_reconstruct<512>(args);
        default:
            return launch_reconstruct<256>(args);
    }
}

}  // namespace digamma::cuda::detail
