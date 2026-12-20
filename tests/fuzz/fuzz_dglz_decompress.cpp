// Fuzz target: the DGLZ decoder.
//
// Layout: u32 little-endian expected_size, then the DGLZ payload. The expected
// size is masked into [1, 16 MiB] and the same limit is passed as
// Config::max_block_size: a corrupt payload must never drive a gigabyte-sized
// allocation (the container default is 1 GiB).

#include <cstddef>
#include <cstdint>
#include <span>

#include "digamma/codec/dglz/dglz.hpp"
#include "fuzz_entry.hpp"

namespace {

// Resource budget for one fuzz input. Big enough for every seed, small enough
// that a mutated size field cannot exhaust the fuzzer's memory.
constexpr std::uint32_t kMaxBlockSize = 16u << 20;  // 16 MiB
constexpr std::uint32_t kSizeMask = kMaxBlockSize - 1;

std::uint32_t load_u32_le(const std::uint8_t* data) noexcept {
    std::uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
        value |= static_cast<std::uint32_t>(data[index]) << (8 * index);
    }
    return value;
}

}  // namespace

extern "C" int FUZZ_ENTRY(const std::uint8_t* data, std::size_t size) {
    if (size < 4) {
        return 0;
    }
    // Masking keeps every input inside the budget (a literal size would reject
    // almost everything a mutator produces); seed prefixes are below the mask,
    // so they pass through unchanged.
    std::uint32_t expected_size = load_u32_le(data) & kSizeMask;
    if (expected_size == 0) {
        expected_size = 1;
    }
    const std::span<const std::byte> payload(reinterpret_cast<const std::byte*>(data) + 4, size - 4);

    digamma::codec::dglz::Config config;
    config.max_block_size = kMaxBlockSize;
    const digamma::codec::dglz::Result result =
        digamma::codec::dglz::decompress(payload, expected_size, config);
    if (result.ok()) {
        std::size_t sink = 0;
        for (const std::byte value : result.bytes) {
            sink += std::to_integer<std::size_t>(value);
        }
        (void)sink;
    }
    return 0;
}
