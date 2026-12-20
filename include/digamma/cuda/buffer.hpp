#pragma once

// RAII wrappers around the CUDA runtime objects the backend needs (device
// memory, pinned host memory, streams) plus copy helpers. Only available in a
// CUDA build (DIGAMMA_WITH_CUDA=ON).
//
// Resource acquisition follows the project convention: constructors cannot
// fail, so the factory functions return Result<T, ResourceError> and every
// other operation returns the same enum instead of throwing.

#include <cstddef>

#include "digamma/config.hpp"

#if DIGAMMA_HAS_CUDA

#include <cuda_runtime.h>

#include "digamma/core/errors.hpp"
#include "digamma/core/resources.hpp"

namespace digamma::cuda {

// Owns a cudaMalloc allocation. Move-only; the moved-from object is empty.
class DeviceBuffer {
public:
    DeviceBuffer() noexcept = default;
    ~DeviceBuffer();

    DeviceBuffer(DeviceBuffer&& other) noexcept;
    DeviceBuffer& operator=(DeviceBuffer&& other) noexcept;
    DeviceBuffer(const DeviceBuffer&) = delete;
    DeviceBuffer& operator=(const DeviceBuffer&) = delete;

    // Allocates `bytes` on the current device. A zero-byte request yields an
    // empty buffer with kOk (no runtime call).
    [[nodiscard]] static core::Result<DeviceBuffer, core::ResourceError> allocate(std::size_t bytes);

    // Frees the allocation (if any); safe to call repeatedly.
    void reset() noexcept;

    [[nodiscard]] void* data() const noexcept { return data_; }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] bool empty() const noexcept { return data_ == nullptr; }

private:
    DeviceBuffer(void* data, std::size_t size) noexcept : data_(data), size_(size) {}

    void* data_ = nullptr;
    std::size_t size_ = 0;
};

// Owns a cudaHostAlloc (page-locked) allocation, the staging memory for
// asynchronous copies. Move-only.
class PinnedBuffer {
public:
    PinnedBuffer() noexcept = default;
    ~PinnedBuffer();

    PinnedBuffer(PinnedBuffer&& other) noexcept;
    PinnedBuffer& operator=(PinnedBuffer&& other) noexcept;
    PinnedBuffer(const PinnedBuffer&) = delete;
    PinnedBuffer& operator=(const PinnedBuffer&) = delete;

    // `flags` are the cudaHostAlloc flags (cudaHostAllocDefault by default).
    [[nodiscard]] static core::Result<PinnedBuffer, core::ResourceError> allocate(
        std::size_t bytes, unsigned int flags = cudaHostAllocDefault);

    void reset() noexcept;

    [[nodiscard]] void* data() const noexcept { return data_; }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] bool empty() const noexcept { return data_ == nullptr; }

private:
    PinnedBuffer(void* data, std::size_t size) noexcept : data_(data), size_(size) {}

    void* data_ = nullptr;
    std::size_t size_ = 0;
};

// Owns a cudaStream_t. A default-constructed Stream is the null stream, which
// is a valid handle (the legacy default stream), so handle() never returns a
// dangling value.
class Stream {
public:
    Stream() noexcept = default;
    ~Stream();

    Stream(Stream&& other) noexcept;
    Stream& operator=(Stream&& other) noexcept;
    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;

    [[nodiscard]] static core::Result<Stream, core::ResourceError> create();
    // Higher priority values run first; the runtime clamps to the supported
    // range (query it with cudaDeviceGetStreamPriorityRange).
    [[nodiscard]] static core::Result<Stream, core::ResourceError> create_with_priority(int priority);

    // Blocks until every queued operation finished.
    [[nodiscard]] core::Result<void, core::ResourceError> synchronize() const;

    void reset() noexcept;

    [[nodiscard]] cudaStream_t handle() const noexcept { return stream_; }

private:
    explicit Stream(cudaStream_t stream) noexcept : stream_(stream) {}

    cudaStream_t stream_ = nullptr;
};

// Host-to-device copies. The async variants only queue the copy on `stream`
// (nullptr = default stream); the caller synchronizes. The synchronous
// variants wait for completion before returning.
[[nodiscard]] core::Result<void, core::ResourceError> copy_h2d_async(void* destination, const void* source,
                                                                   std::size_t bytes,
                                                                   cudaStream_t stream = nullptr);
[[nodiscard]] core::Result<void, core::ResourceError> copy_d2h_async(const void* source, void* destination,
                                                                   std::size_t bytes,
                                                                   cudaStream_t stream = nullptr);
[[nodiscard]] core::Result<void, core::ResourceError> copy_h2d(void* destination, const void* source,
                                                             std::size_t bytes);
[[nodiscard]] core::Result<void, core::ResourceError> copy_d2h(const void* source, void* destination,
                                                             std::size_t bytes);

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
