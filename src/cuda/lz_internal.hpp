#pragma once

// Internal bridge between the host-side LZ parse orchestration and the
// parsing kernel (kernels/lz_parse.cu). The GPU parser is the phase-1 oracle:
// one thread per block, the exact sequential algorithm of the CPU parser.

#include <cstdint>

#include <cuda_runtime.h>

namespace digamma::cuda::detail {

// One token of the DGLZ2 parser, a mirror of codec::dglz2::Token.
struct LzParseToken {
    std::uint32_t kind = 0;  // 0 = literal run, 1 = match
    std::uint32_t position = 0;
    std::uint32_t length = 0;
    std::uint32_t distance = 0;
    std::int32_t rep_index = -1;
};

// One block parsed by one thread.
struct LzParseBlock {
    const std::uint8_t* data = nullptr;
    std::uint32_t size = 0;
    std::uint32_t hash_bits = 16;
    std::uint32_t max_chain = 8;
    std::uint32_t nice_len = 32;
    std::uint32_t lazy = 1;
    std::uint32_t max_window = 1u << 24;
    std::uint32_t max_match = 1u << 20;
    std::uint8_t rep = 1;
    std::uint8_t search_all_reps = 0;
    std::uint32_t* head = nullptr;         // device scratch, 1 << hash_bits
    std::uint32_t* prev = nullptr;         // device scratch, size entries
    LzParseToken* tokens = nullptr;        // device output arena
    std::uint32_t token_capacity = 0;
    std::uint32_t* token_count = nullptr;  // device output
    std::uint32_t* error = nullptr;        // device output, 1 = token overflow
};

struct LzParseLaunchArgs {
    const LzParseBlock* blocks = nullptr;  // device array
    std::uint32_t block_count = 0;
    cudaStream_t stream = nullptr;
};

// Launches the parse kernel (one thread per block). Returns the CUDA status of
// the launch.
[[nodiscard]] cudaError_t lz_parse_launch(const LzParseLaunchArgs& args);

}  // namespace digamma::cuda::detail
