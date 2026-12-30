#pragma once

// Parallel DGLZ2 match finder on the GPU (M8 phase 2): hash-chain construction
// exactly equivalent to the sequential insert_upto, and find_best for every
// position. Only available in a CUDA build (DIGAMMA_WITH_CUDA=ON).

#include <cstdint>
#include <span>
#include <vector>

#include "digamma/config.hpp"

#if DIGAMMA_HAS_CUDA

#include "digamma/core/errors.hpp"
#include "digamma/core/resources.hpp"
#include "digamma/cuda/buffer.hpp"

namespace digamma::cuda {

// The hash chains of one block, as the sequential MatchFinder builds them
// after inserting every position: prev[p] is the previous position with the
// same 5-byte hash (kNil = 0xFFFFFFFF when none), head[b] the last position of
// bucket b. prev4[p] is the previous position with the same 4-byte hash
// (chainless head probe), matching the CPU MatchFinder's head4_ at query time.
struct MatchFinderTables {
    std::uint32_t hash_bits = 16;
    std::vector<std::uint32_t> prev;
    std::vector<std::uint32_t> head;
    std::vector<std::uint32_t> prev4;
};

// Builds the chains on the GPU. `kernel_ms` (optional) receives the summed
// kernel time measured with CUDA events.
[[nodiscard]] core::Result<MatchFinderTables, core::ResourceError> build_match_finder(
    std::span<const std::byte> data, std::uint32_t hash_bits, Stream& stream,
    double* kernel_ms = nullptr);

// Best chain match of every position (length 0, distance 0 when there is none).
struct PositionMatch {
    std::uint32_t length = 0;
    std::uint32_t distance = 0;
};

// Runs find_best for every position on the GPU with the CPU's exact rules
// (max_chain, nice_len, max_window, strictly longer candidates only).
// `kernel_ms` (optional) receives the kernel time measured with CUDA events.
[[nodiscard]] core::Result<std::vector<PositionMatch>, core::ResourceError> find_best_all(
    std::span<const std::byte> data, const MatchFinderTables& tables, std::uint32_t max_chain,
    std::uint32_t nice_len, std::uint32_t max_window, std::uint32_t max_match, Stream& stream,
    double* kernel_ms = nullptr);

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
