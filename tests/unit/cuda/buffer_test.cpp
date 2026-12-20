// RAII wrappers and copy helpers.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

#include "cuda_test_util.hpp"
#include "digamma/cuda/buffer.hpp"
#include "test.hpp"

using namespace digamma::core;
using namespace digamma::cuda;

TEST(cuda_device_buffer_zero_size) {
    const auto empty = DeviceBuffer::allocate(0);
    REQUIRE(empty.ok());
    REQUIRE(empty.value().empty());
    REQUIRE_EQ(empty.value().size(), std::size_t{0});
}

TEST(cuda_device_buffer_lifecycle) {
    if (!digamma::cuda::test::require_device(__func__)) {
        return;
    }

    auto buffer = DeviceBuffer::allocate(4096);
    REQUIRE(buffer.ok());
    REQUIRE(!buffer.value().empty());
    REQUIRE_EQ(buffer.value().size(), std::size_t{4096});
    REQUIRE(buffer.value().data() != nullptr);

    DeviceBuffer moved = std::move(buffer.value());
    REQUIRE(buffer.value().empty());  // the moved-from object is empty by contract
    REQUIRE_EQ(moved.size(), std::size_t{4096});

    moved.reset();
    REQUIRE(moved.empty());
    REQUIRE_EQ(moved.size(), std::size_t{0});
    moved.reset();  // idempotent
}

TEST(cuda_copy_roundtrip) {
    if (!digamma::cuda::test::require_device(__func__)) {
        return;
    }

    std::vector<std::uint32_t> source(1024);
    for (std::size_t i = 0; i < source.size(); ++i) {
        source[i] = static_cast<std::uint32_t>(i) * 2654435761u;
    }
    const std::size_t bytes = source.size() * sizeof(std::uint32_t);

    auto device = DeviceBuffer::allocate(bytes);
    REQUIRE(device.ok());
    REQUIRE(copy_h2d(device.value().data(), source.data(), bytes).ok());

    std::vector<std::uint32_t> destination(source.size(), 0);
    REQUIRE(copy_d2h(device.value().data(), destination.data(), bytes).ok());
    REQUIRE(source == destination);
}

TEST(cuda_pinned_memory_roundtrip) {
    if (!digamma::cuda::test::require_device(__func__)) {
        return;
    }

    constexpr std::size_t bytes = 4096;
    // Separate source and destination: the async h2d copy may still read the
    // source while the host runs, so it must not be overwritten before the
    // stream is synchronized.
    auto source = PinnedBuffer::allocate(bytes);
    auto destination = PinnedBuffer::allocate(bytes);
    REQUIRE(source.ok());
    REQUIRE(destination.ok());
    REQUIRE_EQ(source.value().size(), bytes);
    std::memset(source.value().data(), 0x5A, bytes);
    std::memset(destination.value().data(), 0, bytes);

    auto device = DeviceBuffer::allocate(bytes);
    REQUIRE(device.ok());
    auto stream = Stream::create();
    REQUIRE(stream.ok());

    REQUIRE(copy_h2d_async(device.value().data(), source.value().data(), bytes,
                           stream.value().handle())
                .ok());
    REQUIRE(copy_d2h_async(device.value().data(), destination.value().data(), bytes,
                           stream.value().handle())
                .ok());
    REQUIRE(stream.value().synchronize().ok());

    const auto* received = static_cast<const unsigned char*>(destination.value().data());
    for (std::size_t i = 0; i < bytes; ++i) {
        REQUIRE_EQ(received[i], static_cast<unsigned char>(0x5A));
    }
}

TEST(cuda_stream_priority) {
    if (!digamma::cuda::test::require_device(__func__)) {
        return;
    }

    int least_priority = 0;
    int greatest_priority = 0;
    REQUIRE_EQ(cudaDeviceGetStreamPriorityRange(&least_priority, &greatest_priority), cudaSuccess);

    auto low = Stream::create_with_priority(least_priority);
    auto high = Stream::create_with_priority(greatest_priority);
    REQUIRE(low.ok());
    REQUIRE(high.ok());
    REQUIRE(low.value().handle() != nullptr);
    REQUIRE(high.value().handle() != nullptr);
    REQUIRE(low.value().synchronize().ok());
    REQUIRE(high.value().synchronize().ok());
}
