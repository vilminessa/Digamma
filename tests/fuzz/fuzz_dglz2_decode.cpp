// Fuzz target: the DGLZ2 decoder.
//
// Layout: the 24-byte codec parameter block (digamma/codec/dglz2/params.hpp),
// a u32 little-endian expected_size and the DGLZ2 payload. An invalid
// parameter block falls back to the defaults so mutations still reach the
// decoder. The expected size is masked into [1, 16 MiB] and the same limit is
// passed as max_block_size: a corrupt payload must never drive a gigabyte-sized
// allocation (the container default is 1 GiB).

#include <cstddef>
#include <cstdint>
#include <span>

#include "digamma/codec/dglz2/dglz2.hpp"
#include "digamma/codec/dglz2/params.hpp"
#include "fuzz_entry.hpp"

namespace {

// Resource budget for one fuzz input. Big enough for every seed, small enough
// that a mutated size field cannot exhaust the fuzzer's memory.
constexpr std::uint32_t kMaxBlockSize = 16u << 20;  // 16 MiB
constexpr std::uint32_t kSizeMask = kMaxBlockSize - 1;
constexpr std::size_t kPreamble = digamma::codec::dglz2::kCodecParamsSize + 4;

std::uint32_t load_u32_le(const std::uint8_t* data) noexcept {
    std::uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
        value |= static_cast<std::uint32_t>(data[index]) << (8 * index);
    }
    return value;
}

}  // namespace

extern "C" int FUZZ_ENTRY(const std::uint8_t* data, std::size_t size) {
    if (size < kPreamble) {
        return 0;
    }
    const std::span<const std::byte> bytes(reinterpret_cast<const std::byte*>(data), size);

    digamma::codec::dglz2::CodecParams params =
        digamma::codec::dglz2::params_of(digamma::codec::dglz2::Config{});
    digamma::codec::dglz2::CodecParams parsed;
    if (digamma::codec::dglz2::decode_params(
            bytes.first(digamma::codec::dglz2::kCodecParamsSize), parsed) ==
        digamma::codec::dglz2::Status::kOk) {
        params = parsed;
    }

    // Masking keeps every input inside the budget (a literal size would reject
    // almost everything a mutator produces); seed prefixes are below the mask,
    // so they pass through unchanged.
    std::uint32_t expected_size =
        load_u32_le(data + digamma::codec::dglz2::kCodecParamsSize) & kSizeMask;
    if (expected_size == 0) {
        expected_size = 1;
    }
    const std::span<const std::byte> payload = bytes.subspan(kPreamble);

    const digamma::codec::dglz2::Result result =
        digamma::codec::dglz2::decompress(payload, expected_size, params, kMaxBlockSize);
    if (result.ok()) {
        std::size_t sink = 0;
        for (const std::byte value : result.bytes) {
            sink += std::to_integer<std::size_t>(value);
        }
        (void)sink;
    }
    return 0;
}
