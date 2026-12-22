// Host side of the DGLZ2 decision kernel: runs the parallel match finder for
// every block (build_match_finder + find_best_all), stages the block data and
// the precomputed chain matches, launches the decision kernel once for the
// whole batch and reads the token sequences back.

#include "digamma/cuda/lz_parse.hpp"

#if DIGAMMA_HAS_CUDA

#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

#include <cuda_runtime.h>

#include "cuda_error.hpp"
#include "digamma/codec/detail/dglz2/match_finder.hpp"
#include "digamma/cuda/lz_match.hpp"
#include "lz_internal.hpp"

namespace digamma::cuda {
namespace {

constexpr std::size_t kAlign = 256;

[[nodiscard]] std::size_t align_up(std::size_t value) noexcept {
    return (value + kAlign - 1) & ~(kAlign - 1);
}

}  // namespace

core::Result<std::vector<std::vector<ParseToken>>, core::ResourceError> lz_decide_blocks(
    std::span<const ParseBlock> blocks, Stream& stream, ParseTiming* timing) {
    static_assert(sizeof(PositionMatch) == sizeof(detail::LzChainMatch));
    static_assert(sizeof(ParseToken) == sizeof(detail::LzParseToken));

    const std::size_t block_count = blocks.size();
    std::vector<std::vector<ParseToken>> result(block_count);
    if (blocks.empty()) {
        return result;
    }

    // Untrusted input: every size and parameter is checked before any
    // allocation. The token arena worst case is size + 2 (at most two tokens
    // per match of at least three bytes, plus the trailing literal run).
    for (const ParseBlock& block : blocks) {
        // CPU parity needs the hash size the CPU match finder derives from the
        // block size (ParseParams::hash_bits).
        if (block.data.size() >
                std::numeric_limits<std::uint32_t>::max() - 2 ||
            block.params.hash_bits !=
                codec::dglz2::hash_bits_for_size(block.data.size())) {
            return core::ResourceError::kInvalidArgument;
        }
    }

    // Match finder stage: the chain match of every position does not depend on
    // the parse decisions, so it is computed once per block up front. Cost-aware
    // blocks keep the chains themselves (the priced kernel walks them) and skip
    // the chain-match stage, which the priced pass rebuilds anyway.
    std::vector<std::vector<PositionMatch>> matches(block_count);
    std::vector<MatchFinderTables> tables(block_count);
    for (std::size_t index = 0; index < block_count; ++index) {
        const ParseBlock& block = blocks[index];
        const bool cost_aware = block.params.search_all_reps != 0;
        double chain_ms = 0.0;
        double find_ms = 0.0;
        auto built = build_match_finder(block.data, block.params.hash_bits, stream,
                                        timing != nullptr ? &chain_ms : nullptr);
        if (!built) {
            return built.error();
        }
        tables[index] = std::move(built).value();
        if (timing != nullptr) {
            timing->chains_ms += chain_ms;
        }
        if (cost_aware) {
            continue;
        }
        auto found = find_best_all(block.data, tables[index], block.params.max_chain,
                                   block.params.nice_len, block.params.max_window,
                                   block.params.max_match, stream,
                                   timing != nullptr ? &find_ms : nullptr);
        if (!found) {
            return found.error();
        }
        matches[index] = std::move(found).value();
        if (timing != nullptr) {
            timing->find_best_ms += find_ms;
        }
    }

    // --- Staging layout: data | chains | prevs | tokens | counts | errors |
    //     plain blocks | priced blocks ---
    std::vector<std::size_t> data_offsets(block_count);
    std::vector<std::size_t> chain_offsets(block_count);
    std::vector<std::size_t> prev_offsets(block_count);
    std::vector<std::size_t> token_offsets(block_count);
    std::vector<std::uint32_t> token_capacities(block_count);
    std::size_t data_bytes = 0;
    std::size_t chain_bytes = 0;
    std::size_t prev_bytes = 0;
    std::size_t token_bytes = 0;
    for (std::size_t index = 0; index < block_count; ++index) {
        const ParseBlock& block = blocks[index];
        const std::size_t size = block.data.size();
        data_offsets[index] = data_bytes;
        data_bytes += align_up(size);
        chain_offsets[index] = chain_bytes;
        chain_bytes += align_up(size * sizeof(detail::LzChainMatch));
        if (block.params.search_all_reps != 0) {
            prev_offsets[index] = prev_bytes;
            prev_bytes += align_up(size * sizeof(std::uint32_t));
        }
        token_capacities[index] = static_cast<std::uint32_t>(size + 2);
        token_offsets[index] = token_bytes;
        token_bytes += align_up(static_cast<std::size_t>(token_capacities[index]) *
                                sizeof(detail::LzParseToken));
    }
    const std::size_t data_region = 0;
    const std::size_t chain_region = data_region + align_up(data_bytes);
    const std::size_t prev_region = chain_region + align_up(chain_bytes);
    const std::size_t token_region = prev_region + align_up(prev_bytes);
    const std::size_t counts_region = token_region + align_up(token_bytes);
    const std::size_t errors_region = counts_region + align_up(block_count * sizeof(std::uint32_t));
    // One full array worth of room for each descriptor list (the split is only
    // known after the upload loop).
    const std::size_t blocks_region = errors_region + align_up(block_count * sizeof(std::uint32_t));
    const std::size_t priced_blocks_region =
        blocks_region + align_up(block_count * sizeof(detail::LzDecideBlock));
    const std::size_t total_bytes =
        priced_blocks_region + align_up(block_count * sizeof(detail::LzDecideBlock));

    core::Result<DeviceBuffer, core::ResourceError> scratch = DeviceBuffer::allocate(total_bytes);
    if (!scratch) {
        return scratch.error();
    }
    DeviceBuffer buffer = std::move(scratch).value();
    auto* const base = static_cast<std::uint8_t*>(buffer.data());
    auto* const counts = reinterpret_cast<std::uint32_t*>(base + counts_region);
    auto* const errors = reinterpret_cast<std::uint32_t*>(base + errors_region);
    auto* const descriptors = reinterpret_cast<detail::LzDecideBlock*>(base + blocks_region);

    // --- Upload ------------------------------------------------------------
    const auto upload = [&stream](void* destination, const void* source,
                                  std::size_t bytes) -> core::ResourceError {
        if (bytes == 0) {
            return core::ResourceError::kOk;
        }
        const core::Result<void, core::ResourceError> copied =
            copy_h2d_async(destination, source, bytes, stream.handle());
        return copied ? core::ResourceError::kOk : copied.error();
    };

    std::vector<detail::LzDecideBlock> host_blocks;
    std::vector<detail::LzDecideBlock> host_priced_blocks;
    host_blocks.reserve(block_count);
    for (std::size_t index = 0; index < block_count; ++index) {
        const ParseBlock& block = blocks[index];
        const bool cost_aware = block.params.search_all_reps != 0;
        if (const core::ResourceError error =
                upload(base + data_region + data_offsets[index], block.data.data(),
                       block.data.size());
            error != core::ResourceError::kOk) {
            return error;
        }
        if (const core::ResourceError error = upload(
                base + chain_region + chain_offsets[index], matches[index].data(),
                matches[index].size() * sizeof(detail::LzChainMatch));
            error != core::ResourceError::kOk) {
            return error;
        }
        if (cost_aware) {
            if (const core::ResourceError error =
                    upload(base + prev_region + prev_offsets[index], tables[index].prev.data(),
                           tables[index].prev.size() * sizeof(std::uint32_t));
                error != core::ResourceError::kOk) {
                return error;
            }
        }

        detail::LzDecideBlock descriptor;
        descriptor.data = base + data_region + data_offsets[index];
        descriptor.size = static_cast<std::uint32_t>(block.data.size());
        descriptor.chain = reinterpret_cast<const detail::LzChainMatch*>(
            base + chain_region + chain_offsets[index]);
        descriptor.prev = reinterpret_cast<const std::uint32_t*>(
            base + prev_region + prev_offsets[index]);
        descriptor.max_chain = block.params.max_chain;
        descriptor.nice_len = block.params.nice_len;
        descriptor.lazy = block.params.lazy;
        descriptor.max_window = block.params.max_window;
        descriptor.max_match = block.params.max_match;
        descriptor.rep = block.params.rep ? 1 : 0;
        descriptor.search_all_reps = block.params.search_all_reps ? 1 : 0;
        descriptor.tokens = reinterpret_cast<detail::LzParseToken*>(
            base + token_region + token_offsets[index]);
        descriptor.token_capacity = token_capacities[index];
        descriptor.token_count = counts + index;
        descriptor.error = errors + index;
        if (cost_aware) {
            host_priced_blocks.push_back(descriptor);
        } else {
            host_blocks.push_back(descriptor);
        }
    }
    if (const cudaError_t status =
            cudaMemsetAsync(counts, 0, block_count * sizeof(std::uint32_t), stream.handle());
        status != cudaSuccess) {
        return detail::to_resource_error(status);
    }
    if (const cudaError_t status =
            cudaMemsetAsync(errors, 0, block_count * sizeof(std::uint32_t), stream.handle());
        status != cudaSuccess) {
        return detail::to_resource_error(status);
    }
    if (!host_blocks.empty()) {
        if (const core::ResourceError error = upload(
                descriptors, host_blocks.data(),
                host_blocks.size() * sizeof(detail::LzDecideBlock));
            error != core::ResourceError::kOk) {
            return error;
        }
    }
    auto* const priced_descriptors =
        reinterpret_cast<detail::LzDecideBlock*>(base + priced_blocks_region);
    if (!host_priced_blocks.empty()) {
        if (const core::ResourceError error = upload(
                priced_descriptors, host_priced_blocks.data(),
                host_priced_blocks.size() * sizeof(detail::LzDecideBlock));
            error != core::ResourceError::kOk) {
            return error;
        }
    }

    // --- Launch ------------------------------------------------------------
    detail::LzDecideLaunchArgs args;
    args.blocks = host_blocks.empty() ? nullptr : descriptors;
    args.block_count = static_cast<std::uint32_t>(host_blocks.size());
    args.priced_blocks = host_priced_blocks.empty() ? nullptr : priced_descriptors;
    args.priced_block_count = static_cast<std::uint32_t>(host_priced_blocks.size());
    args.stream = stream.handle();

    cudaEvent_t start = nullptr;
    cudaEvent_t stop = nullptr;
    if (timing != nullptr && cudaEventCreate(&start) == cudaSuccess &&
        cudaEventCreate(&stop) == cudaSuccess) {
        cudaEventRecord(start, stream.handle());
    } else {
        if (start != nullptr) {
            cudaEventDestroy(start);
        }
        if (stop != nullptr) {
            cudaEventDestroy(stop);
        }
        start = nullptr;  // timing is best effort, never a reason to fail the parse
        stop = nullptr;
    }

    const cudaError_t launched = detail::lz_decide_launch(args);
    if (start != nullptr) {
        cudaEventRecord(stop, stream.handle());
    }
    const core::Result<void, core::ResourceError> synchronized = stream.synchronize();
    if (start != nullptr) {
        float milliseconds = 0.0f;
        if (cudaEventElapsedTime(&milliseconds, start, stop) == cudaSuccess) {
            timing->decide_ms += static_cast<double>(milliseconds);
        }
        cudaEventDestroy(start);
        cudaEventDestroy(stop);
    }
    if (launched != cudaSuccess) {
        return detail::to_resource_error(launched);
    }
    if (!synchronized) {
        return synchronized.error();
    }

    // --- Read back ---------------------------------------------------------
    std::vector<std::uint32_t> host_counts(block_count);
    std::vector<std::uint32_t> host_errors(block_count);
    if (const core::Result<void, core::ResourceError> copied = copy_d2h(
            counts, host_counts.data(), host_counts.size() * sizeof(std::uint32_t));
        !copied) {
        return copied.error();
    }
    if (const core::Result<void, core::ResourceError> copied = copy_d2h(
            errors, host_errors.data(), host_errors.size() * sizeof(std::uint32_t));
        !copied) {
        return copied.error();
    }
    for (std::size_t index = 0; index < block_count; ++index) {
        if (host_errors[index] != 0 || host_counts[index] > token_capacities[index]) {
            return core::ResourceError::kDeviceError;
        }
        result[index].resize(host_counts[index]);
        if (host_counts[index] == 0) {
            continue;
        }
        const core::Result<void, core::ResourceError> copied = copy_d2h(
            reinterpret_cast<const detail::LzParseToken*>(base + token_region +
                                                          token_offsets[index]),
            result[index].data(), host_counts[index] * sizeof(ParseToken));
        if (!copied) {
            return copied.error();
        }
    }
    return result;
}

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
