// Property test with a small LCG: random data shapes, block sizes, chunkings
// and codecs; every emitted block must decode to its input slice and the whole
// stream must round trip byte for byte.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "stream_test_support.hpp"

namespace {

using namespace stream_test;

struct Lcg {
    std::uint32_t state;
    std::uint32_t next() {
        state = state * 1664525u + 1013904223u;
        return state;
    }
};

std::vector<std::byte> make_data(std::uint32_t kind, std::size_t size, std::uint32_t seed) {
    std::vector<std::byte> data;
    switch (kind % 3) {
        case 0:
            data = text_bytes(size);
            break;
        case 1:
            data = random_bytes(size, seed);
            break;
        default:
            data = rep_bytes(size);
            break;
    }
    return data;
}

}  // namespace

TEST(stream_property_roundtrip) {
    Lcg lcg{0x12345678u};
    for (int iteration = 0; iteration < 10; ++iteration) {
        const std::size_t size = lcg.next() % 20000;
        const std::uint32_t block_size = 1 + lcg.next() % 8192;
        const std::uint8_t codec = (lcg.next() & 1) != 0 ? kCodecDglz2 : kCodecDglz;
        const std::size_t chunk = 1 + lcg.next() % 3000;
        const std::vector<std::byte> data = make_data(lcg.next(), size, lcg.next());
        const std::span<const std::byte> input(data);

        // Compression: every block decodes to the matching input slice.
        CompressStream compressor = make_compressor(codec, block_size);
        const std::vector<CollectedBlock> blocks = compress_blocks(input, compressor, chunk);
        std::size_t offset = 0;
        for (const CollectedBlock& block : blocks) {
            const std::size_t expected = std::min<std::size_t>(block_size, data.size() - offset);
            REQUIRE_EQ(block.uncompressed_size, static_cast<std::uint32_t>(expected));
            const std::vector<std::byte> decoded = decode_block(codec, block.payload, block.uncompressed_size);
            REQUIRE_EQ(decoded.size(), expected);
            REQUIRE(std::equal(decoded.begin(), decoded.end(),
                               data.begin() + static_cast<std::ptrdiff_t>(offset)));
            offset += expected;
        }
        REQUIRE_EQ(offset, data.size());

        // Decompression with a different chunking gives the same bytes.
        std::vector<std::byte> stream_bytes;
        for (const CollectedBlock& block : blocks) {
            stream_bytes.insert(stream_bytes.end(), block.payload.begin(), block.payload.end());
        }
        DecompressStream decoder = make_decoder(codec);
        const std::size_t decode_chunk = 1 + lcg.next() % 4000;
        REQUIRE(decompress_all(stream_bytes, decoder, decode_chunk) == data);
    }
}
