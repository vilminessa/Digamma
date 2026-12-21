// Fuzz target: the media wrapper payload (docs/MEDIA.md).
//
// Layout: a u32 little-endian expected_size, then the payload. The size is
// masked into [0, 16 MiB] and the same value is passed as max_block_size: a
// corrupt entry table must never drive a gigabyte-sized allocation (the
// container default is 1 GiB). The parameter block is the DGLZ2 defaults, so
// mutated payloads reach the envelope parser and both recipe 0 paths (DGLZ2
// and STORE).

#include <cstddef>
#include <cstdint>
#include <span>

#include "digamma/codec/media/media.hpp"
#include "fuzz_entry.hpp"

namespace {

// Resource budget for one fuzz input. Big enough for every seed, small enough
// that a mutated size field cannot exhaust the fuzzer's memory.
constexpr std::uint32_t kMaxBlockSize = 16u << 20;  // 16 MiB
// The whole [0, kMaxBlockSize] range is reachable, the 16 MiB boundary
// included (a plain mask with kMaxBlockSize - 1 would stop one short).
constexpr std::uint32_t kSizeRange = kMaxBlockSize + 1;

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
    const std::uint32_t expected_size = load_u32_le(data) % kSizeRange;
    const std::span<const std::byte> payload(reinterpret_cast<const std::byte*>(data) + 4, size - 4);

    const digamma::codec::media::Result result = digamma::codec::media::decompress(
        payload, expected_size,
        digamma::codec::media::params_of(digamma::codec::media::Config{}), kMaxBlockSize);
    if (result.ok()) {
        std::size_t sink = 0;
        for (const std::byte value : result.bytes) {
            sink += std::to_integer<std::size_t>(value);
        }
        (void)sink;
    }
    return 0;
}
