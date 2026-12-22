// Host side of the GPU DGLZ2 parser: staging, the launch and the token
// read-back. One thread per block in phase 1, so every block owns its own
// hash table and chain array.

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
    std::vector<std::size_t> data_offsets(block_count);
    std::vector<std::size_t> head_offsets(block_count);
    std::vector<std::size_t> prev_offsets(block_count);
    std::vector<std::size_t> token_offsets(block_count);
    std::vector<std::uint32_t> token_capacities(block_count);
    std::size_t data_bytes = 0;
    std::size_t head_bytes = 0;
    std::size_t prev_bytes = 0;
    std::size_t token_bytes = 0;
    for (std::size_t index = 0; index < block_count; ++index) {
        const ParseBlock& block = blocks[index];
        // CPU parity needs the hash size the CPU match finder derives from the
        // block size (ParseParams::hash_bits).
        // size + 2 must stay a u32 (the token arena capacity below), so the
        // limit is checked before the addition can wrap.
        if (block.data.size() >
                std::numeric_limits<std::uint32_t>::max() - std::uint32_t{2} ||
            block.params.hash_bits !=
                codec::dglz2::hash_bits_for_size(block.data.size())) {
            return core::ResourceError::kInvalidArgument;
        }
        data_offsets[index] = data_bytes;
        data_bytes += align_up(block.data.size());
        head_offsets[index] = head_bytes;
        head_bytes += align_up(std::size_t{1} << block.params.hash_bits) * sizeof(std::uint32_t);
        prev_offsets[index] = prev_bytes;
        prev_bytes += align_up(block.data.size()) * sizeof(std::uint32_t);
        // At most two tokens per three input bytes plus the trailing run; the
        // exact worst case is size + 2.
        token_capacities[index] = static_cast<std::uint32_t>(block.data.size() + 2);
        token_offsets[index] = token_bytes;
        token_bytes += align_up(static_cast<std::size_t>(token_capacities[index]) *
                                sizeof(detail::LzParseToken));
    }
    // One buffer, regions in order: all data, all hash heads, all chains, all
    // token arenas, then the counters and the descriptors.
    const std::size_t data_region = 0;
    const std::size_t head_region = align_up(data_bytes);
    const std::size_t prev_region = head_region + align_up(head_bytes);
    const std::size_t token_region = prev_region + align_up(prev_bytes);
    const std::size_t counts_offset = token_region + align_up(token_bytes);
    const std::size_t errors_offset = counts_offset + align_up(block_count * sizeof(std::uint32_t));
    const std::size_t descriptors_offset =
        errors_offset + align_up(block_count * sizeof(std::uint32_t));
    const std::size_t total_bytes =
        descriptors_offset + align_up(block_count * sizeof(detail::LzParseBlock));

    core::Result<DeviceBuffer, core::ResourceError> scratch = DeviceBuffer::allocate(total_bytes);
    if (!scratch) {
        return scratch.error();
    }
    DeviceBuffer buffer = std::move(scratch).value();
    auto* const base = static_cast<std::uint8_t*>(buffer.data());
    auto* const counts = reinterpret_cast<std::uint32_t*>(base + counts_offset);
    auto* const errors = reinterpret_cast<std::uint32_t*>(base + errors_offset);
    auto* const descriptors =
        reinterpret_cast<detail::LzParseBlock*>(base + descriptors_offset);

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

    std::vector<detail::LzParseBlock> host_descriptors(block_count);
    for (std::size_t index = 0; index < block_count; ++index) {
        const ParseBlock& block = blocks[index];
        const std::uint32_t size = static_cast<std::uint32_t>(block.data.size());
        if (const core::ResourceError error =
                upload(base + data_region + data_offsets[index], block.data.data(),
                       block.data.size());
            error != core::ResourceError::kOk) {
            return error;
        }
        // Empty hash chains and chain links.
        if (const cudaError_t status = cudaMemsetAsync(
                base + head_region + head_offsets[index], 0xFF,
                (std::size_t{1} << block.params.hash_bits) * sizeof(std::uint32_t),
                stream.handle());
            status != cudaSuccess) {
            return detail::to_resource_error(status);
        }
        if (const cudaError_t status = cudaMemsetAsync(
                base + prev_region + prev_offsets[index], 0xFF,
                std::size_t{size} * sizeof(std::uint32_t), stream.handle());
            status != cudaSuccess) {
            return detail::to_resource_error(status);
        }

        detail::LzParseBlock& descriptor = host_descriptors[index];
        descriptor.data = base + data_region + data_offsets[index];
        descriptor.size = size;
        descriptor.hash_bits = block.params.hash_bits;
        descriptor.max_chain = block.params.max_chain;
        descriptor.nice_len = block.params.nice_len;
        descriptor.lazy = block.params.lazy;
        descriptor.max_window = block.params.max_window;
        descriptor.max_match = block.params.max_match;
        descriptor.rep = block.params.rep ? 1 : 0;
        descriptor.search_all_reps = block.params.search_all_reps ? 1 : 0;
        descriptor.head =
            reinterpret_cast<std::uint32_t*>(base + head_region + head_offsets[index]);
        descriptor.prev =
            reinterpret_cast<std::uint32_t*>(base + prev_region + prev_offsets[index]);
        descriptor.tokens = reinterpret_cast<detail::LzParseToken*>(
            base + token_region + token_offsets[index]);
        descriptor.token_capacity = token_capacities[index];
        descriptor.token_count = counts + index;
        descriptor.error = errors + index;
    }
    const std::uint32_t zero = 0;
    for (std::size_t index = 0; index < block_count; ++index) {
        if (const core::ResourceError error = upload(counts + index, &zero, sizeof(zero));
            error != core::ResourceError::kOk) {
            return error;
        }
        if (const core::ResourceError error = upload(errors + index, &zero, sizeof(zero));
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

    // --- Launch ------------------------------------------------------------
    detail::LzParseLaunchArgs args;
    args.blocks = descriptors;
    args.block_count = static_cast<std::uint32_t>(block_count);
    args.stream = stream.handle();
    if (const cudaError_t status = detail::lz_parse_launch(args); status != cudaSuccess) {
        return detail::to_resource_error(status);
    }
    if (const core::Result<void, core::ResourceError> synchronized = stream.synchronize();
        !synchronized) {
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
