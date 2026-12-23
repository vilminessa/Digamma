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
    switch (kind % 4) {
        case 0:
            return text_bytes(size);
        case 1:
            return random_bytes(size, seed);
        case 2:
            return mixed_bytes(size / 2, size - size / 2);
        default:
            return rep_bytes(size);
    }
}

}  // namespace

TEST(stream_property_order1_lit) {
    // Order-1 LIT contexts (lit_ctx_bits >= 4) carry a 32-byte presence bitmap
    // and the compact model: the stream decoder must handle them, not only the
    // block decoder.
    Lcg lcg{0x5eed1234u};
    for (int iteration = 0; iteration < 8; ++iteration) {
        const std::size_t size = 2000 + lcg.next() % 9000;
        const std::uint32_t block_size = 512 + lcg.next() % 2048;
        const std::size_t chunk = 1 + lcg.next() % 1500;
        const std::vector<std::byte> data =
            make_data(static_cast<std::uint32_t>(iteration), size, lcg.next());

        dglz2::Config config;
        config.lit_ctx_bits = iteration % 2 == 0 ? std::uint8_t{4} : std::uint8_t{8};
        config.adaptive = false;  // force the LIT context model
        config.segment_shift = iteration % 3 == 0 ? std::uint8_t{16} : std::uint8_t{0};
        CompressStream compressor(config, block_size);
        const std::vector<CollectedBlock> blocks = compress_blocks(data, compressor, chunk);

        const dglz2::CodecParams params = dglz2::params_of(config);
        std::size_t offset = 0;
        for (const CollectedBlock& block : blocks) {
            const std::size_t expected = std::min<std::size_t>(block_size, data.size() - offset);
            REQUIRE_EQ(block.uncompressed_size, static_cast<std::uint32_t>(expected));
            const dglz2::Result result =
                dglz2::decompress(block.payload, block.uncompressed_size, params);
            REQUIRE_EQ(result.status, Status::kOk);
            REQUIRE(std::equal(result.bytes.begin(), result.bytes.end(),
                               data.begin() + static_cast<std::ptrdiff_t>(offset)));
            offset += expected;
        }
        REQUIRE_EQ(offset, data.size());

        std::vector<std::byte> stream_bytes;
        for (const CollectedBlock& block : blocks) {
            stream_bytes.insert(stream_bytes.end(), block.payload.begin(), block.payload.end());
        }
        DecompressStream decoder(params);
        REQUIRE(decompress_all(stream_bytes, decoder, 1 + lcg.next() % 2000) == data);
    }
}

TEST(stream_property_roundtrip) {
    Lcg lcg{0x12345678u};
    for (int iteration = 0; iteration < 60; ++iteration) {
        const std::size_t size = lcg.next() % 12000;
        // A floor on the block size keeps the block count (and the run time)
        // bounded while still crossing many boundaries.
        const std::uint32_t block_size = 256 + lcg.next() % 4096;
        const std::size_t chunk = 1 + lcg.next() % 2000;
        const std::uint32_t seed = lcg.next();
        // Data shapes cycle with the iteration so every branch is covered.
        const std::vector<std::byte> data = make_data(static_cast<std::uint32_t>(iteration), size, seed);
        const std::span<const std::byte> input(data);

        if (iteration % 5 == 4) {
            // STORE: every block is declared explicitly and copied through.
            DecompressStream decoder = make_decoder(kCodecStore);
            std::vector<std::byte> output;
            std::size_t offset = 0;
            while (offset < data.size()) {
                const std::size_t take = std::min<std::size_t>(block_size, data.size() - offset);
                REQUIRE_EQ(decoder.push_block(std::span<const std::byte>(data).subspan(offset, take),
                                              static_cast<std::uint32_t>(take)),
                           Status::kOk);
                std::vector<std::byte> out(decoder.pending_size());
                std::size_t written = 0;
                REQUIRE_EQ(decoder.next(out, written), Status::kOk);
                REQUIRE_EQ(written, take);
                output.insert(output.end(), out.begin(), out.end());
                offset += take;
            }
            REQUIRE_EQ(decoder.finish(), Status::kOk);
            REQUIRE(output == data);
            continue;
        }

        const std::uint8_t codec = (iteration % 2) == 0 ? kCodecDglz : kCodecDglz2;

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
