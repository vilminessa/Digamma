// Validating kernel: the GPU result must match the CPU reference.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "cuda_test_util.hpp"
#include "digamma/cuda/buffer.hpp"
#include "digamma/cuda/checksum.hpp"
#include "test.hpp"

using namespace digamma::core;
using namespace digamma::cuda;

TEST(cuda_checksum_host_reference) {
    REQUIRE_EQ(checksum_host(nullptr, 0), std::uint64_t{0});

    const std::uint8_t one = 0xAB;
    REQUIRE_EQ(checksum_host(&one, 1), std::uint64_t{0xAB});

    const std::uint64_t word = 0x0102030405060708ull;
    REQUIRE_EQ(checksum_host(&word, sizeof(word)), word);

    const std::uint8_t two[] = {0x01, 0x02};
    REQUIRE_EQ(checksum_host(two, 2), std::uint64_t{0x0201});

    // Identical words cancel out under XOR.
    const std::uint64_t pair[] = {0x1122334455667788ull, 0x1122334455667788ull};
    REQUIRE_EQ(checksum_host(pair, sizeof(pair)), std::uint64_t{0});
}

TEST(cuda_checksum_matches_reference) {
    if (!digamma::cuda::test::require_device(__func__)) {
        return;
    }

    const std::vector<std::size_t> sizes{0, 1, 7, 8, 9, 255, 1024, (1u << 20) + 3};
    for (const std::size_t size : sizes) {
        std::vector<std::uint8_t> data(size);
        for (std::size_t i = 0; i < size; ++i) {
            data[i] = static_cast<std::uint8_t>((i * 131u + 7u) & 0xFFu);
        }
        const auto result = checksum_device(data.data(), data.size());
        REQUIRE(result.ok());
        REQUIRE_EQ(result.value(), checksum_host(data.data(), data.size()));
    }
}

TEST(cuda_checksum_pinned_stream) {
    if (!digamma::cuda::test::require_device(__func__)) {
        return;
    }

    constexpr std::size_t bytes = 4096;
    auto pinned = PinnedBuffer::allocate(bytes);
    REQUIRE(pinned.ok());
    auto* bytes_data = static_cast<std::uint8_t*>(pinned.value().data());
    for (std::size_t i = 0; i < bytes; ++i) {
        bytes_data[i] = static_cast<std::uint8_t>(i);
    }
    auto stream = Stream::create();
    REQUIRE(stream.ok());

    const auto result = checksum_device(pinned.value().data(), bytes, stream.value().handle());
    REQUIRE(result.ok());
    REQUIRE_EQ(result.value(), checksum_host(pinned.value().data(), bytes));
}
