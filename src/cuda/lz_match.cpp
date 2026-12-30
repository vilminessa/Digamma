// Host side of the parallel DGLZ2 match finder: staging, launches and the
// read-back of the chains and of the per-position best matches.

#include "digamma/cuda/lz_match.hpp"

#if DIGAMMA_HAS_CUDA

#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

#include <cuda_runtime.h>

#include "cuda_error.hpp"
#include "lz_internal.hpp"

namespace digamma::cuda {
namespace {

constexpr std::size_t kAlign = 256;

[[nodiscard]] std::size_t align_up(std::size_t value) noexcept {
    return (value + kAlign - 1) & ~(kAlign - 1);
}

// One event pair around the launches; elapsed only when requested.
class KernelTimer {
public:
    explicit KernelTimer(double* out, cudaStream_t stream) : out_(out), stream_(stream) {
        if (out_ == nullptr) {
            return;
        }
        if (cudaEventCreate(&start_) != cudaSuccess) {
            out_ = nullptr;
            return;
        }
        if (cudaEventCreate(&stop_) != cudaSuccess) {
            cudaEventDestroy(start_);
            start_ = nullptr;
            out_ = nullptr;
            return;
        }
        cudaEventRecord(start_, stream_);
    }
    void stop() {
        if (out_ == nullptr) {
            return;
        }
        cudaEventRecord(stop_, stream_);
        cudaEventSynchronize(stop_);
        float milliseconds = 0.0f;
        cudaEventElapsedTime(&milliseconds, start_, stop_);
        *out_ = static_cast<double>(milliseconds);
    }
    ~KernelTimer() {
        if (start_ != nullptr) {
            cudaEventDestroy(start_);
        }
        if (stop_ != nullptr) {
            cudaEventDestroy(stop_);
        }
    }
    KernelTimer(const KernelTimer&) = delete;
    KernelTimer& operator=(const KernelTimer&) = delete;

private:
    double* out_ = nullptr;
    cudaStream_t stream_ = nullptr;
    cudaEvent_t start_ = nullptr;
    cudaEvent_t stop_ = nullptr;
};

}  // namespace

core::Result<MatchFinderTables, core::ResourceError> build_match_finder(
    std::span<const std::byte> data, std::uint32_t hash_bits, Stream& stream,
    double* kernel_ms) {
    if (data.size() > std::numeric_limits<std::uint32_t>::max() || hash_bits < 2 ||
        hash_bits > 31) {
        return core::ResourceError::kInvalidArgument;
    }
    const std::size_t size = data.size();
    const std::size_t buckets = std::size_t{1} << hash_bits;
    const std::uint32_t hash4_bits = hash_bits - 2;
    const std::size_t buckets4 = std::size_t{1} << hash4_bits;

    // data | hash[n] | offsets[B+1] | cursor[B] | sorted[n] | temp[n] | head[B] | prev[n] | prev4[n] | desc[2]
    const std::size_t data_offset = 0;
    const std::size_t hash_offset = align_up(size);
    const std::size_t offsets_offset = hash_offset + align_up(size * sizeof(std::uint32_t));
    const std::size_t cursor_offset =
        offsets_offset + align_up((buckets + 1) * sizeof(std::uint32_t));
    const std::size_t sorted_offset = cursor_offset + align_up(buckets * sizeof(std::uint32_t));
    const std::size_t temp_offset = sorted_offset + align_up(size * sizeof(std::uint32_t));
    const std::size_t head_offset = temp_offset + align_up(size * sizeof(std::uint32_t));
    const std::size_t prev_offset = head_offset + align_up(buckets * sizeof(std::uint32_t));
    const std::size_t prev4_offset = prev_offset + align_up(size * sizeof(std::uint32_t));
    const std::size_t descriptor_offset = prev4_offset + align_up(size * sizeof(std::uint32_t));
    const std::size_t total_bytes =
        descriptor_offset + align_up(2 * sizeof(detail::LzHashChain));

    core::Result<DeviceBuffer, core::ResourceError> scratch = DeviceBuffer::allocate(total_bytes);
    if (!scratch) {
        return scratch.error();
    }
    DeviceBuffer buffer = std::move(scratch).value();
    auto* const base = static_cast<std::uint8_t*>(buffer.data());
    auto* const descriptors = reinterpret_cast<detail::LzHashChain*>(base + descriptor_offset);

    if (!data.empty()) {
        if (const core::Result<void, core::ResourceError> copied =
                copy_h2d_async(base + data_offset, data.data(), size, stream.handle());
            !copied) {
            return copied.error();
        }
    }
    if (const cudaError_t status =
            cudaMemsetAsync(base + offsets_offset, 0, buckets * sizeof(std::uint32_t),
                            stream.handle());
        status != cudaSuccess) {
        return detail::to_resource_error(status);
    }
    // Positions without a full hash are never linked: prev/prev4 stay kNil.
    if (size > 0) {
        if (const cudaError_t status = cudaMemsetAsync(base + prev_offset, 0xFF,
                                                       size * sizeof(std::uint32_t),
                                                       stream.handle());
            status != cudaSuccess) {
            return detail::to_resource_error(status);
        }
        if (const cudaError_t status = cudaMemsetAsync(base + prev4_offset, 0xFF,
                                                       size * sizeof(std::uint32_t),
                                                       stream.handle());
            status != cudaSuccess) {
            return detail::to_resource_error(status);
        }
    }

    detail::LzHashChain descriptor;
    descriptor.data = base + data_offset;
    descriptor.size = static_cast<std::uint32_t>(size);
    descriptor.hash_bits = hash_bits;
    descriptor.hash = reinterpret_cast<std::uint32_t*>(base + hash_offset);
    descriptor.offsets = reinterpret_cast<std::uint32_t*>(base + offsets_offset);
    descriptor.cursor = reinterpret_cast<std::uint32_t*>(base + cursor_offset);
    descriptor.sorted = reinterpret_cast<std::uint32_t*>(base + sorted_offset);
    descriptor.temp = reinterpret_cast<std::uint32_t*>(base + temp_offset);
    descriptor.head = reinterpret_cast<std::uint32_t*>(base + head_offset);
    descriptor.prev = reinterpret_cast<std::uint32_t*>(base + prev_offset);
    descriptor.prev4 = reinterpret_cast<std::uint32_t*>(base + prev4_offset);

    detail::LzHashChain descriptor4 = descriptor;
    descriptor4.hash_bits = hash4_bits;
    descriptor4.prev = descriptor.prev4;  // build 4-byte predecessors into prev4

    if (const core::Result<void, core::ResourceError> copied =
            copy_h2d_async(descriptors, &descriptor, sizeof(descriptor), stream.handle());
        !copied) {
        return copied.error();
    }
    if (const core::Result<void, core::ResourceError> copied = copy_h2d_async(
            descriptors + 1, &descriptor4, sizeof(descriptor4), stream.handle());
        !copied) {
        return copied.error();
    }

    detail::LzHashChainLaunchArgs args;
    args.blocks = descriptors;
    args.block_count = 1;
    args.stream = stream.handle();
    detail::LzHashChainLaunchArgs args4 = args;
    args4.blocks = descriptors + 1;
    {
        KernelTimer timer(kernel_ms, stream.handle());
        if (const cudaError_t status = detail::lz_hash_chain_launch(args);
            status != cudaSuccess) {
            return detail::to_resource_error(status);
        }
        if (const cudaError_t status = detail::lz_hash_chain4_launch(args4);
            status != cudaSuccess) {
            return detail::to_resource_error(status);
        }
        timer.stop();
    }
    if (const core::Result<void, core::ResourceError> synchronized = stream.synchronize();
        !synchronized) {
        return synchronized.error();
    }

    MatchFinderTables tables;
    tables.hash_bits = hash_bits;
    tables.head.resize(buckets);
    tables.prev.resize(size);
    tables.prev4.resize(size);
    if (!tables.head.empty()) {
        if (const core::Result<void, core::ResourceError> copied = copy_d2h(
                base + head_offset, tables.head.data(), buckets * sizeof(std::uint32_t));
            !copied) {
            return copied.error();
        }
    }
    if (!tables.prev.empty()) {
        if (const core::Result<void, core::ResourceError> copied =
                copy_d2h(base + prev_offset, tables.prev.data(), size * sizeof(std::uint32_t));
            !copied) {
            return copied.error();
        }
    }
    if (!tables.prev4.empty()) {
        if (const core::Result<void, core::ResourceError> copied =
                copy_d2h(base + prev4_offset, tables.prev4.data(), size * sizeof(std::uint32_t));
            !copied) {
            return copied.error();
        }
    }
    return tables;
}

core::Result<std::vector<PositionMatch>, core::ResourceError> find_best_all(
    std::span<const std::byte> data, const MatchFinderTables& tables, std::uint32_t max_chain,
    std::uint32_t nice_len, std::uint32_t max_window, std::uint32_t max_match, Stream& stream,
    double* kernel_ms) {
    if (data.size() > std::numeric_limits<std::uint32_t>::max() ||
        tables.hash_bits < 2 || tables.hash_bits > 31 ||
        tables.prev.size() != data.size() ||
        tables.head.size() != (std::size_t{1} << tables.hash_bits) ||
        tables.prev4.size() != data.size()) {
        return core::ResourceError::kInvalidArgument;
    }
    const std::size_t size = data.size();
    const std::size_t prev_bytes = tables.prev.size() * sizeof(std::uint32_t);
    const std::size_t prev4_bytes = tables.prev4.size() * sizeof(std::uint32_t);

    const std::size_t data_offset = 0;
    const std::size_t prev_offset = align_up(size);
    const std::size_t prev4_offset = prev_offset + align_up(prev_bytes);
    const std::size_t lengths_offset = prev4_offset + align_up(prev4_bytes);
    const std::size_t distances_offset =
        lengths_offset + align_up(size * sizeof(std::uint32_t));
    const std::size_t descriptor_offset =
        distances_offset + align_up(size * sizeof(std::uint32_t));
    const std::size_t total_bytes = descriptor_offset + align_up(sizeof(detail::LzFindBest));

    core::Result<DeviceBuffer, core::ResourceError> scratch = DeviceBuffer::allocate(total_bytes);
    if (!scratch) {
        return scratch.error();
    }
    DeviceBuffer buffer = std::move(scratch).value();
    auto* const base = static_cast<std::uint8_t*>(buffer.data());
    auto* const descriptors = reinterpret_cast<detail::LzFindBest*>(base + descriptor_offset);

    if (!data.empty()) {
        if (const core::Result<void, core::ResourceError> copied =
                copy_h2d_async(base + data_offset, data.data(), size, stream.handle());
            !copied) {
            return copied.error();
        }
    }
    if (prev_bytes > 0) {
        if (const core::Result<void, core::ResourceError> copied = copy_h2d_async(
                base + prev_offset, tables.prev.data(), prev_bytes, stream.handle());
            !copied) {
            return copied.error();
        }
    }
    if (prev4_bytes > 0) {
        if (const core::Result<void, core::ResourceError> copied = copy_h2d_async(
                base + prev4_offset, tables.prev4.data(), prev4_bytes, stream.handle());
            !copied) {
            return copied.error();
        }
    }

    detail::LzFindBest descriptor;
    descriptor.data = base + data_offset;
    descriptor.size = static_cast<std::uint32_t>(size);
    descriptor.prev = reinterpret_cast<const std::uint32_t*>(base + prev_offset);
    descriptor.prev4 = reinterpret_cast<const std::uint32_t*>(base + prev4_offset);
    descriptor.max_chain = max_chain;
    descriptor.nice_len = nice_len;
    descriptor.max_window = max_window;
    descriptor.max_match = max_match;
    descriptor.lengths = reinterpret_cast<std::uint32_t*>(base + lengths_offset);
    descriptor.distances = reinterpret_cast<std::uint32_t*>(base + distances_offset);
    if (const core::Result<void, core::ResourceError> copied =
            copy_h2d_async(descriptors, &descriptor, sizeof(descriptor), stream.handle());
        !copied) {
        return copied.error();
    }

    detail::LzFindBestLaunchArgs args;
    args.blocks = descriptors;
    args.block_count = 1;
    args.stream = stream.handle();
    {
        KernelTimer timer(kernel_ms, stream.handle());
        if (const cudaError_t status = detail::lz_find_best_launch(args); status != cudaSuccess) {
            return detail::to_resource_error(status);
        }
        timer.stop();
    }
    if (const core::Result<void, core::ResourceError> synchronized = stream.synchronize();
        !synchronized) {
        return synchronized.error();
    }

    std::vector<std::uint32_t> lengths(size);
    std::vector<std::uint32_t> distances(size);
    if (size > 0) {
        if (const core::Result<void, core::ResourceError> copied =
                copy_d2h(base + lengths_offset, lengths.data(), size * sizeof(std::uint32_t));
            !copied) {
            return copied.error();
        }
        if (const core::Result<void, core::ResourceError> copied = copy_d2h(
                base + distances_offset, distances.data(), size * sizeof(std::uint32_t));
            !copied) {
            return copied.error();
        }
    }
    std::vector<PositionMatch> matches(size);
    for (std::size_t index = 0; index < size; ++index) {
        matches[index] = PositionMatch{lengths[index], distances[index]};
    }
    return matches;
}

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
