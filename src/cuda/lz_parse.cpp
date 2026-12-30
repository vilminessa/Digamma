// Host side of the GPU DGLZ2 parser: staging, the launch and the token
// read-back. One thread per block in phase 1, so every block owns its own
// hash table and chain array.
//
// The token arena is not sized to the worst case of every block: blocks run
// in waves with a bounded token arena, and a block whose kernel reports a
// token overflow is retried with a doubled capacity (token_arena.hpp).

#include "digamma/cuda/lz_parse.hpp"

#if DIGAMMA_HAS_CUDA

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

#include <cuda_runtime.h>

#include "cuda_error.hpp"
#include "digamma/codec/detail/dglz2/match_finder.hpp"
#include "lz_internal.hpp"
#include "token_arena.hpp"

namespace digamma::cuda {
namespace {

constexpr std::size_t kAlign = 256;
constexpr std::uint32_t kNil = 0xFFFFFFFFu;

// The device tokens are read back straight into the public mirror type.
static_assert(sizeof(ParseToken) == sizeof(detail::LzParseToken));

[[nodiscard]] std::size_t align_up(std::size_t value) noexcept {
    return (value + kAlign - 1) & ~(kAlign - 1);
}

}  // namespace

core::Result<std::vector<std::vector<ParseToken>>, core::ResourceError> lz_parse_blocks(
    std::span<const ParseBlock> blocks, Stream& stream) {
    const std::size_t block_count = blocks.size();
    std::vector<std::vector<ParseToken>> result(block_count);
    if (blocks.empty()) {
        return result;
    }

    // Untrusted input: every size and parameter is checked before any
    // allocation.
    for (const ParseBlock& block : blocks) {
        // CPU parity needs the hash size the CPU match finder derives from the
        // block size (ParseParams::hash_bits).
        // size + 2 must stay a u32 (the token arena capacity), so the limit is
        // checked before the addition can wrap.
        if (block.data.size() > std::numeric_limits<std::uint32_t>::max() - 2 ||
            block.params.hash_bits !=
                codec::dglz2::hash_bits_for_size(block.data.size())) {
            return core::ResourceError::kInvalidArgument;
        }
    }

    // Per-block token capacity: starts at a guess far below the worst case
    // (size + 2) and doubles only for blocks whose parse overflows it.
    std::vector<std::uint32_t> capacities(block_count);
    std::vector<std::size_t> pending;
    pending.reserve(block_count);
    for (std::size_t index = 0; index < block_count; ++index) {
        capacities[index] = detail::initial_token_capacity(blocks[index].data.size());
        pending.push_back(index);
    }

    // One wave: stages the given blocks with their current capacities, runs
    // the kernel and reads back the tokens of every block that did not
    // overflow. The device buffer is released before the next wave starts, so
    // the peak VRAM is one wave, not the whole batch.
    const auto run_wave = [&](const std::vector<std::size_t>& wave,
                               std::vector<std::uint32_t>& host_counts,
                               std::vector<std::uint32_t>& host_errors)
        -> core::Result<void, core::ResourceError> {
        const std::size_t wave_count = wave.size();
        std::vector<std::size_t> data_offsets(wave_count);
        std::vector<std::size_t> head_offsets(wave_count);
        std::vector<std::size_t> head4_offsets(wave_count);
        std::vector<std::size_t> prev_offsets(wave_count);
        std::vector<std::size_t> token_offsets(wave_count);
        std::vector<std::size_t> scratch_offsets(wave_count);
        std::vector<std::uint32_t> token_capacities(wave_count);
        std::size_t data_bytes = 0;
        std::size_t head_bytes = 0;
        std::size_t head4_bytes = 0;
        std::size_t prev_bytes = 0;
        std::size_t token_bytes = 0;
        std::size_t scratch_bytes = 0;
        const std::size_t scratch_per_block = detail::lz_priced_scratch_bytes();
        for (std::size_t local = 0; local < wave_count; ++local) {
            const ParseBlock& block = blocks[wave[local]];
            data_offsets[local] = data_bytes;
            data_bytes += align_up(block.data.size());
            head_offsets[local] = head_bytes;
            head_bytes +=
                align_up(std::size_t{1} << block.params.hash_bits) * sizeof(std::uint32_t);
            head4_offsets[local] = head4_bytes;
            head4_bytes += align_up(std::size_t{1} << (block.params.hash_bits - 2)) *
                           sizeof(std::uint32_t);
            prev_offsets[local] = prev_bytes;
            prev_bytes += align_up(block.data.size()) * sizeof(std::uint32_t);
            token_capacities[local] = capacities[wave[local]];
            token_offsets[local] = token_bytes;
            token_bytes += detail::token_arena_bytes(token_capacities[local]);
            scratch_offsets[local] = scratch_bytes;
            scratch_bytes += align_up(scratch_per_block);
        }
        // One buffer, regions in order: all data, all hash heads, all 4-byte heads,
        // all chains, all token arenas, all price scratch, then counters/descriptors.
        const std::size_t data_region = 0;
        const std::size_t head_region = align_up(data_bytes);
        const std::size_t head4_region = head_region + align_up(head_bytes);
        const std::size_t prev_region = head4_region + align_up(head4_bytes);
        const std::size_t token_region = prev_region + align_up(prev_bytes);
        const std::size_t scratch_region = token_region + align_up(token_bytes);
        const std::size_t counts_offset = scratch_region + align_up(scratch_bytes);
        const std::size_t errors_offset =
            counts_offset + align_up(wave_count * sizeof(std::uint32_t));
        const std::size_t descriptors_offset =
            errors_offset + align_up(wave_count * sizeof(std::uint32_t));
        const std::size_t total_bytes =
            descriptors_offset + align_up(wave_count * sizeof(detail::LzParseBlock));

        detail::record_token_arena(token_bytes, total_bytes);
        core::Result<DeviceBuffer, core::ResourceError> scratch =
            DeviceBuffer::allocate(total_bytes);
        if (!scratch) {
            return scratch.error();
        }
        DeviceBuffer buffer = std::move(scratch).value();
        auto* const base = static_cast<std::uint8_t*>(buffer.data());
        auto* const counts = reinterpret_cast<std::uint32_t*>(base + counts_offset);
        auto* const errors = reinterpret_cast<std::uint32_t*>(base + errors_offset);
        auto* const descriptors =
            reinterpret_cast<detail::LzParseBlock*>(base + descriptors_offset);

        // --- Upload --------------------------------------------------------
        const auto upload = [&stream](void* destination, const void* source,
                                      std::size_t bytes) -> core::ResourceError {
            if (bytes == 0) {
                return core::ResourceError::kOk;
            }
            const core::Result<void, core::ResourceError> copied =
                copy_h2d_async(destination, source, bytes, stream.handle());
            return copied ? core::ResourceError::kOk : copied.error();
        };

        std::vector<detail::LzParseBlock> host_descriptors(wave_count);
        for (std::size_t local = 0; local < wave_count; ++local) {
            const ParseBlock& block = blocks[wave[local]];
            const std::uint32_t size = static_cast<std::uint32_t>(block.data.size());
            if (const core::ResourceError error =
                    upload(base + data_region + data_offsets[local], block.data.data(),
                           block.data.size());
                error != core::ResourceError::kOk) {
                return error;
            }
            // Empty hash chains and chain links.
            if (const cudaError_t status = cudaMemsetAsync(
                    base + head_region + head_offsets[local], 0xFF,
                    (std::size_t{1} << block.params.hash_bits) * sizeof(std::uint32_t),
                    stream.handle());
                status != cudaSuccess) {
                return detail::to_resource_error(status);
            }
            if (const cudaError_t status = cudaMemsetAsync(
                    base + head4_region + head4_offsets[local], 0xFF,
                    (std::size_t{1} << (block.params.hash_bits - 2)) * sizeof(std::uint32_t),
                    stream.handle());
                status != cudaSuccess) {
                return detail::to_resource_error(status);
            }
            if (const cudaError_t status = cudaMemsetAsync(
                    base + prev_region + prev_offsets[local], 0xFF,
                    std::size_t{size} * sizeof(std::uint32_t), stream.handle());
                status != cudaSuccess) {
                return detail::to_resource_error(status);
            }

            detail::LzParseBlock& descriptor = host_descriptors[local];
            descriptor.data = base + data_region + data_offsets[local];
            descriptor.size = size;
            descriptor.hash_bits = block.params.hash_bits;
            descriptor.max_chain = block.params.max_chain;
            descriptor.nice_len = block.params.nice_len;
            descriptor.lazy = block.params.lazy;
            descriptor.max_window = block.params.max_window;
            descriptor.max_match = block.params.max_match;
            descriptor.rep = block.params.rep ? 1 : 0;
            descriptor.search_all_reps = block.params.search_all_reps ? 1 : 0;
            descriptor.parse_mode = block.params.parse_mode;
            descriptor.optimal_window = block.params.optimal_window;
            descriptor.head =
                reinterpret_cast<std::uint32_t*>(base + head_region + head_offsets[local]);
            descriptor.head4 =
                reinterpret_cast<std::uint32_t*>(base + head4_region + head4_offsets[local]);
            descriptor.prev =
                reinterpret_cast<std::uint32_t*>(base + prev_region + prev_offsets[local]);
            descriptor.tokens = reinterpret_cast<detail::LzParseToken*>(
                base + token_region + token_offsets[local]);
            descriptor.token_capacity = token_capacities[local];
            descriptor.token_count = counts + local;
            descriptor.error = errors + local;
            descriptor.lit_ctx_bits = block.params.lit_ctx_bits;
            descriptor.scratch = base + scratch_region + scratch_offsets[local];
            descriptor.scratch_bytes = static_cast<std::uint32_t>(scratch_per_block);
        }
        const std::uint32_t zero = 0;
        for (std::size_t local = 0; local < wave_count; ++local) {
            if (const core::ResourceError error = upload(counts + local, &zero, sizeof(zero));
                error != core::ResourceError::kOk) {
                return error;
            }
            if (const core::ResourceError error = upload(errors + local, &zero, sizeof(zero));
                error != core::ResourceError::kOk) {
                return error;
            }
        }
        if (const core::ResourceError error =
                upload(descriptors, host_descriptors.data(),
                       host_descriptors.size() * sizeof(detail::LzParseBlock));
            error != core::ResourceError::kOk) {
            return error;
        }

        // --- Launch --------------------------------------------------------
        detail::LzParseLaunchArgs args;
        args.blocks = descriptors;
        args.block_count = static_cast<std::uint32_t>(wave_count);
        args.stream = stream.handle();
        if (const cudaError_t status = detail::lz_parse_launch(args); status != cudaSuccess) {
            return detail::to_resource_error(status);
        }
        if (const core::Result<void, core::ResourceError> synchronized = stream.synchronize();
            !synchronized) {
            return synchronized.error();
        }

        // --- Read back -----------------------------------------------------
        host_counts.assign(wave_count, 0);
        host_errors.assign(wave_count, 0);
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
        for (std::size_t local = 0; local < wave_count; ++local) {
            if (host_errors[local] != 0 ||
                host_counts[local] > token_capacities[local]) {
                continue;  // the caller classifies it
            }
            result[wave[local]].resize(host_counts[local]);
            if (host_counts[local] == 0) {
                continue;
            }
            const core::Result<void, core::ResourceError> copied = copy_d2h(
                reinterpret_cast<const detail::LzParseToken*>(base + token_region +
                                                              token_offsets[local]),
                result[wave[local]].data(), host_counts[local] * sizeof(ParseToken));
            if (!copied) {
                return copied.error();
            }
        }
        return {};
    };

    while (!pending.empty()) {
        // Greedy wave packing under the token-arena budget. A single block
        // larger than the budget still runs, alone in its wave.
        std::vector<std::size_t> wave;
        std::vector<std::size_t> rest;
        wave.reserve(pending.size());
        rest.reserve(pending.size());
        std::size_t wave_token_bytes = 0;
        for (const std::size_t index : pending) {
            const std::size_t bytes = detail::token_arena_bytes(capacities[index]) +
                                      align_up(detail::lz_priced_scratch_bytes());
            if (!wave.empty() && !detail::token_arena_wave_fits(wave_token_bytes, bytes)) {
                rest.push_back(index);
                continue;
            }
            wave.push_back(index);
            wave_token_bytes += bytes;
        }

        std::vector<std::uint32_t> host_counts;
        std::vector<std::uint32_t> host_errors;
        const core::Result<void, core::ResourceError> ran =
            run_wave(wave, host_counts, host_errors);
        if (!ran) {
            return ran.error();
        }

        pending = std::move(rest);
        for (std::size_t local = 0; local < wave.size(); ++local) {
            const std::size_t index = wave[local];
            if (host_errors[local] != 0) {
                const std::size_t size = blocks[index].data.size();
                if (capacities[index] >= detail::max_token_capacity(size)) {
                    // Even the worst-case arena overflowed: report as before.
                    return core::ResourceError::kDeviceError;
                }
                capacities[index] = detail::grow_token_capacity(capacities[index], size);
                pending.push_back(index);
            } else if (host_counts[local] > capacities[index]) {
                return core::ResourceError::kDeviceError;
            }
        }
    }
    return result;
}

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
