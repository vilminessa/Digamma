#include "digamma/cuda/buffer.hpp"

#if DIGAMMA_HAS_CUDA

#include <utility>

#include "cuda_error.hpp"

namespace digamma::cuda {

// --- DeviceBuffer ---------------------------------------------------------

DeviceBuffer::~DeviceBuffer() {
    reset();
}

DeviceBuffer::DeviceBuffer(DeviceBuffer&& other) noexcept
    : data_(std::exchange(other.data_, nullptr)), size_(std::exchange(other.size_, 0)) {}

DeviceBuffer& DeviceBuffer::operator=(DeviceBuffer&& other) noexcept {
    if (this != &other) {
        reset();
        data_ = std::exchange(other.data_, nullptr);
        size_ = std::exchange(other.size_, 0);
    }
    return *this;
}

core::Result<DeviceBuffer, core::ResourceError> DeviceBuffer::allocate(std::size_t bytes) {
    if (bytes == 0) {
        return DeviceBuffer{};
    }
    void* data = nullptr;
    if (const cudaError_t status = cudaMalloc(&data, bytes); status != cudaSuccess) {
        return detail::to_resource_error(status);
    }
    return DeviceBuffer(data, bytes);
}

void DeviceBuffer::reset() noexcept {
    if (data_ != nullptr) {
        cudaFree(data_);  // a destructor cannot report, so the status is dropped
        data_ = nullptr;
        size_ = 0;
    }
}

// --- PinnedBuffer ---------------------------------------------------------

PinnedBuffer::~PinnedBuffer() {
    reset();
}

PinnedBuffer::PinnedBuffer(PinnedBuffer&& other) noexcept
    : data_(std::exchange(other.data_, nullptr)), size_(std::exchange(other.size_, 0)) {}

PinnedBuffer& PinnedBuffer::operator=(PinnedBuffer&& other) noexcept {
    if (this != &other) {
        reset();
        data_ = std::exchange(other.data_, nullptr);
        size_ = std::exchange(other.size_, 0);
    }
    return *this;
}

core::Result<PinnedBuffer, core::ResourceError> PinnedBuffer::allocate(std::size_t bytes,
                                                                      unsigned int flags) {
    if (bytes == 0) {
        return PinnedBuffer{};
    }
    void* data = nullptr;
    if (const cudaError_t status = cudaHostAlloc(&data, bytes, flags); status != cudaSuccess) {
        return detail::to_resource_error(status);
    }
    return PinnedBuffer(data, bytes);
}

void PinnedBuffer::reset() noexcept {
    if (data_ != nullptr) {
        cudaFreeHost(data_);
        data_ = nullptr;
        size_ = 0;
    }
}

// --- Stream ---------------------------------------------------------------

Stream::~Stream() {
    reset();
}

Stream::Stream(Stream&& other) noexcept : stream_(std::exchange(other.stream_, nullptr)) {}

Stream& Stream::operator=(Stream&& other) noexcept {
    if (this != &other) {
        reset();
        stream_ = std::exchange(other.stream_, nullptr);
    }
    return *this;
}

core::Result<Stream, core::ResourceError> Stream::create() {
    cudaStream_t stream = nullptr;
    if (const cudaError_t status = cudaStreamCreate(&stream); status != cudaSuccess) {
        return detail::to_resource_error(status);
    }
    return Stream(stream);
}

core::Result<Stream, core::ResourceError> Stream::create_with_priority(int priority) {
    cudaStream_t stream = nullptr;
    if (const cudaError_t status = cudaStreamCreateWithPriority(&stream, cudaStreamDefault, priority);
        status != cudaSuccess) {
        return detail::to_resource_error(status);
    }
    return Stream(stream);
}

core::Result<void, core::ResourceError> Stream::synchronize() const {
    if (const cudaError_t status = cudaStreamSynchronize(stream_); status != cudaSuccess) {
        return detail::to_resource_error(status);
    }
    return {};
}

void Stream::reset() noexcept {
    if (stream_ != nullptr) {
        cudaStreamDestroy(stream_);
        stream_ = nullptr;
    }
}

// --- Copies ---------------------------------------------------------------

core::Result<void, core::ResourceError> copy_h2d_async(void* destination, const void* source,
                                                       std::size_t bytes, cudaStream_t stream) {
    if (bytes == 0) {
        return {};
    }
    if (const cudaError_t status =
            cudaMemcpyAsync(destination, source, bytes, cudaMemcpyHostToDevice, stream);
        status != cudaSuccess) {
        return detail::to_resource_error(status);
    }
    return {};
}

core::Result<void, core::ResourceError> copy_d2h_async(const void* source, void* destination,
                                                       std::size_t bytes, cudaStream_t stream) {
    if (bytes == 0) {
        return {};
    }
    if (const cudaError_t status =
            cudaMemcpyAsync(destination, source, bytes, cudaMemcpyDeviceToHost, stream);
        status != cudaSuccess) {
        return detail::to_resource_error(status);
    }
    return {};
}

core::Result<void, core::ResourceError> copy_h2d(void* destination, const void* source,
                                                 std::size_t bytes) {
    if (bytes == 0) {
        return {};
    }
    if (const cudaError_t status = cudaMemcpy(destination, source, bytes, cudaMemcpyHostToDevice);
        status != cudaSuccess) {
        return detail::to_resource_error(status);
    }
    return {};
}

core::Result<void, core::ResourceError> copy_d2h(const void* source, void* destination,
                                                 std::size_t bytes) {
    if (bytes == 0) {
        return {};
    }
    if (const cudaError_t status = cudaMemcpy(destination, source, bytes, cudaMemcpyDeviceToHost);
        status != cudaSuccess) {
        return detail::to_resource_error(status);
    }
    return {};
}

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
