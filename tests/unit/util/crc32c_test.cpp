#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "digamma/util/crc32c.hpp"
#include "test.hpp"

using digamma::util::crc32c;

namespace {

std::span<const std::byte> as_bytes(std::string_view text) {
    return std::as_bytes(std::span<const char>(text.data(), text.size()));
}

}  // namespace

TEST(crc32c_empty) {
    REQUIRE_EQ(crc32c(std::span<const std::byte>{}), uint32_t{0});
    // An empty chunk leaves a chained seed untouched.
    REQUIRE_EQ(crc32c(std::span<const std::byte>{}, 0x12345678u), uint32_t{0x12345678});
}

TEST(crc32c_known_vector) {
    // Standard check value for CRC-32C.
    REQUIRE_EQ(crc32c(as_bytes("123456789")), uint32_t{0xE3069283});
}

TEST(crc32c_seed_chaining) {
    constexpr std::string_view kText = "123456789";
    const uint32_t whole = crc32c(as_bytes(kText));
    for (std::size_t split = 0; split <= kText.size(); ++split) {
        const uint32_t first = crc32c(as_bytes(kText.substr(0, split)));
        const uint32_t second = crc32c(as_bytes(kText.substr(split)), first);
        REQUIRE_EQ(second, whole);
    }
}

TEST(crc32c_long_buffer_chunking) {
    // A pattern longer than one 8-byte hardware block, fed in uneven chunks.
    std::string text;
    for (int index = 0; index < 200; ++index) {
        text.push_back(static_cast<char>('a' + (index % 26)));
    }
    const uint32_t whole = crc32c(as_bytes(text));

    uint32_t chained = 0;
    std::size_t offset = 0;
    constexpr std::size_t kChunks[] = {1, 7, 8, 13, 3};
    std::size_t chunk_index = 0;
    while (offset < text.size()) {
        const std::size_t count = std::min(kChunks[chunk_index % 5], text.size() - offset);
        chained = crc32c(as_bytes(std::string_view(text).substr(offset, count)), chained);
        offset += count;
        ++chunk_index;
    }
    REQUIRE_EQ(chained, whole);
}
