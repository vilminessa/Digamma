// CUDA block backend for DGLZ2: entropy decode through the CUDA entropy seam,
// then the LZ token reconstruction kernel. The reconstructed block is copied
// back once into the caller's span.

#include "digamma/cuda/dglz2_block_backend.hpp"

#if DIGAMMA_HAS_CUDA

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

#include <cuda_runtime.h>

#include "cuda_error.hpp"
#include "cuda_util.hpp"
#include "digamma/codec/detail/dglz2/token_block.hpp"
#include "digamma/cuda/buffer.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"
#include "digamma/cuda/dglz2_backend.hpp"
#include "rans_internal.hpp"

namespace digamma::cuda {
namespace {

using codec::dglz2::BackendError;
using codec::dglz2::BlockDecodeJob;
using codec::dglz2::BlockMetrics;
using detail::DeviceGuard;

constexpr std::size_t kAlign = 256;
constexpr int kBlockSize = 256;  // threads per CTA of the reconstruction kernel

[[nodiscard]] std::size_t align_up(std::size_t value) noexcept {
    return (value + kAlign - 1) & ~(kAlign - 1);
}

// RAII pair of CUDA events around the reconstruction launch. Timing is
// diagnostic, so a failed creation or record only disables the measurement;
// whatever was created is destroyed on every path, including the error
// returns of the launch and the synchronize.
class EventTimer {
public:
    explicit EventTimer(cudaStream_t stream) : stream_(stream) {
        cudaEvent_t start = nullptr;
        if (cudaEventCreate(&start) != cudaSuccess) {
            return;
        }
        start_ = start;
        cudaEvent_t stop = nullptr;
        if (cudaEventCreate(&stop) != cudaSuccess) {
            return;  // the destructor still destroys start
        }
        stop_ = stop;
        recording_ = cudaEventRecord(start_, stream_) == cudaSuccess;
    }
    ~EventTimer() {
        if (start_ != nullptr) {
            cudaEventDestroy(start_);
        }
        if (stop_ != nullptr) {
            cudaEventDestroy(stop_);
        }
    }
    EventTimer(const EventTimer&) = delete;
    EventTimer& operator=(const EventTimer&) = delete;

    void stop() noexcept {
        if (recording_) {
            recording_ = cudaEventRecord(stop_, stream_) == cudaSuccess;
        }
    }
    [[nodiscard]] std::uint64_t elapsed_ns() const noexcept {
        float milliseconds = 0.0f;
        if (!recording_ || cudaEventElapsedTime(&milliseconds, start_, stop_) != cudaSuccess) {
            return 0;
        }
        return static_cast<std::uint64_t>(milliseconds * 1'000'000.0f);
    }

private:
    cudaStream_t stream_ = nullptr;
    cudaEvent_t start_ = nullptr;
    cudaEvent_t stop_ = nullptr;
    bool recording_ = false;
};

// One block that passed the entropy stage and goes on to reconstruction.
struct StagedBlock {
    std::size_t job = 0;  // index in the caller's batch
    codec::dglz2::TokenBlock tokens;
    std::uint32_t window = 0;
    std::uint8_t rep = 0;
    bool accelerated = false;      // the entropy stage ran on the GPU too
    std::size_t stream_base = 0;   // in the scratch buffer
    std::size_t output_offset = 0; // in the scratch buffer
};

class CudaBlockBackend final : public codec::dglz2::BlockBackend {
public:
    CudaBlockBackend(std::uint64_t vram_budget, int device)
        : vram_budget_(vram_budget), device_(device),
          entropy_(make_cuda_entropy_backend(vram_budget, device)) {}

    [[nodiscard]] const char* name() const noexcept override { return "cuda"; }

    [[nodiscard]] BackendError decode(std::span<const BlockDecodeJob> blocks,
                                     std::span<std::byte> out,
                                     std::span<codec::dglz2::Status> statuses) override {
        using codec::dglz2::Status;
        // The backend instance (and its shared entropy backend, stream and
        // workspace) is reused by every worker of a parallel extraction.
        const std::lock_guard<std::mutex> lock(mutex_);
        ++metrics_.calls;
        if (statuses.size() != blocks.size()) {
            return BackendError::kDeclined;  // malformed call: let the CPU path answer
        }

        // Untrusted input: validate every block against the output before any
        // allocation or device work.
        std::vector<bool> pending(blocks.size(), false);
        for (std::size_t index = 0; index < blocks.size(); ++index) {
            const BlockDecodeJob& job = blocks[index];
            statuses[index] = Status::kInvalid;
            if (job.expected_size == 0 || job.max_block_size == 0 ||
                job.expected_size > job.max_block_size) {
                continue;
            }
            if (job.out_offset > out.size() || job.expected_size > out.size() - job.out_offset) {
                continue;
            }
            pending[index] = true;
        }

        // Conservative device estimate of the reconstruction staging: the
        // token streams are bounded by 4 raw bytes per block byte, plus the
        // output, descriptors and statuses. The entropy backend checks its own
        // staging against the same budget.
        std::uint64_t estimate = 0;
        for (std::size_t index = 0; index < blocks.size(); ++index) {
            if (pending[index]) {
                estimate += 5ull * blocks[index].expected_size + 512;
            }
        }
        if (estimate == 0) {
            return BackendError::kOk;  // nothing valid to decode
        }
        if (!budget_allows(estimate)) {
            return BackendError::kDeclined;  // 0 = no VRAM, never "unlimited"
        }

        const DeviceGuard guard(device_);

        // Entropy stage (CUDA seam). A block that fails keeps that status.
        std::vector<StagedBlock> staged;
        staged.reserve(blocks.size());
        for (std::size_t index = 0; index < blocks.size(); ++index) {
            if (!pending[index]) {
                continue;
            }
            const BlockDecodeJob& job = blocks[index];
            StagedBlock item;
            item.job = index;
            statuses[index] = decode_token_streams(job.payload, job.expected_size, job.params,
                                                   item.tokens, job.max_block_size,
                                                   entropy_.get());
            const codec::dglz2::Metrics entropy_metrics = entropy_->take_metrics();
            if (statuses[index] != Status::kOk) {
                continue;
            }
            const codec::dglz2::BlockHeader& header = item.tokens.header;
            item.window = job.params.window == 0 ? codec::lz::kMaxWindow : job.params.window;
            item.rep = (header.flags & codec::dglz2::kHdrFlagRep) != 0 ? 1 : 0;
            item.accelerated = entropy_metrics.accelerated_calls > 0;
            staged.push_back(std::move(item));
        }
        if (staged.empty()) {
            return BackendError::kOk;
        }

        // --- Scratch layout: streams | outputs | descriptors | statuses -----
        std::size_t stream_bytes = 0;
        std::size_t output_bytes = 0;
        for (StagedBlock& item : staged) {
            item.stream_base = stream_bytes;
            for (std::size_t stream = 0; stream < codec::dglz2::kStreamCount; ++stream) {
                stream_bytes += item.tokens.streams.data[stream].size();
            }
            item.output_offset = output_bytes;
            output_bytes += item.tokens.header.uncompressed_size;
        }
        const std::size_t descriptors_offset = align_up(stream_bytes) + align_up(output_bytes);
        const std::size_t statuses_offset =
            descriptors_offset + align_up(staged.size() * sizeof(detail::RansReconstructBlock));
        const std::size_t total_bytes = statuses_offset + align_up(staged.size());
        if (!budget_allows(total_bytes)) {
            return BackendError::kDeclined;
        }
        core::Result<DeviceBuffer, core::ResourceError> scratch =
            DeviceBuffer::allocate(total_bytes);
        if (!scratch) {
            return BackendError::kOutOfMemory;
        }
        DeviceBuffer buffer = std::move(scratch).value();
        auto* const base = static_cast<std::uint8_t*>(buffer.data());

        // --- Descriptors and stream upload ---------------------------------
        std::vector<detail::RansReconstructBlock> descriptors(staged.size());
        for (std::size_t index = 0; index < staged.size(); ++index) {
            StagedBlock& item = staged[index];
            detail::RansReconstructBlock& descriptor = descriptors[index];
            std::size_t offset = item.stream_base;  // each block starts at its own base
            for (std::size_t stream = 0; stream < codec::dglz2::kStreamCount; ++stream) {
                const std::vector<std::byte>& data = item.tokens.streams.data[stream];
                descriptor.streams[stream] = base + offset;
                descriptor.stream_sizes[stream] = static_cast<std::uint32_t>(data.size());
                if (!data.empty()) {
                    if (const core::Result<void, core::ResourceError> copied = copy_h2d_async(
                            base + offset, data.data(), data.size(), stream_.handle());
                        !copied) {
                        return BackendError::kDeviceError;
                    }
                }
                offset += data.size();
            }
            descriptor.output = base + align_up(stream_bytes) + item.output_offset;
            descriptor.raw_size = item.tokens.header.uncompressed_size;
            descriptor.window = item.window;
            descriptor.rep = item.rep;
            descriptor.status = base + statuses_offset + index;
        }
        if (const core::Result<void, core::ResourceError> copied = copy_h2d_async(
                base + descriptors_offset, descriptors.data(),
                descriptors.size() * sizeof(detail::RansReconstructBlock), stream_.handle());
            !copied) {
            return BackendError::kDeviceError;
        }

        // --- Reconstruction kernel (one CTA per block) ---------------------
        detail::RansReconstructLaunchArgs args;
        args.blocks = reinterpret_cast<const detail::RansReconstructBlock*>(
            base + descriptors_offset);
        args.block_count = static_cast<std::uint32_t>(descriptors.size());
        args.stream = stream_.handle();
        args.block_size = kBlockSize;
        // Kernel-only timing for the report (best effort: events may fail).
        EventTimer timer(stream_.handle());
        if (const cudaError_t status = detail::rans_reconstruct_launch(args);
            status != cudaSuccess) {
            return BackendError::kDeviceError;
        }
        timer.stop();
        if (const core::Result<void, core::ResourceError> synchronized = stream_.synchronize();
            !synchronized) {
            return BackendError::kDeviceError;
        }
        metrics_.reconstruct_ns += timer.elapsed_ns();

        // --- Read back -----------------------------------------------------
        std::vector<std::uint8_t> codes(staged.size(), 0);
        if (const core::Result<void, core::ResourceError> copied =
                copy_d2h(base + statuses_offset, codes.data(), codes.size());
            !copied) {
            return BackendError::kDeviceError;
        }
        for (std::size_t index = 0; index < staged.size(); ++index) {
            const StagedBlock& item = staged[index];
            statuses[item.job] = static_cast<codec::dglz2::Status>(codes[index]);
            if (codes[index] == 0) {
                if (const core::Result<void, core::ResourceError> copied = copy_d2h(
                        base + align_up(stream_bytes) + item.output_offset,
                        out.data() + blocks[item.job].out_offset,
                        item.tokens.header.uncompressed_size);
                    !copied) {
                    return BackendError::kDeviceError;
                }
                if (item.accelerated) {
                    ++metrics_.accelerated_blocks;
                }
                metrics_.raw_bytes += item.tokens.header.uncompressed_size;
            }
        }
        return BackendError::kOk;
    }

    [[nodiscard]] BlockMetrics take_metrics() noexcept override {
        const std::lock_guard<std::mutex> lock(mutex_);
        const BlockMetrics result = metrics_;
        metrics_ = BlockMetrics{};
        return result;
    }

private:
    [[nodiscard]] bool budget_allows(std::uint64_t bytes) const noexcept {
        if (vram_budget_ == kUnlimitedVramBytes) {
            return true;
        }
        if (vram_budget_ == 0) {
            return false;
        }
        return bytes <= vram_budget_;
    }

    std::uint64_t vram_budget_ = kUnlimitedVramBytes;
    int device_ = -1;
    Stream stream_;  // null stream by default: a valid handle
    std::unique_ptr<codec::dglz2::Backend> entropy_;
    mutable std::mutex mutex_;  // serializes decode/take_metrics on a shared instance
    BlockMetrics metrics_{};
};

}  // namespace

std::unique_ptr<codec::dglz2::BlockBackend> make_cuda_block_backend(
    std::uint64_t vram_budget_bytes, int device_index) {
    return std::make_unique<CudaBlockBackend>(vram_budget_bytes, device_index);
}

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
