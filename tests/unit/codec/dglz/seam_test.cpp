// The LZ/rANS seam: the entropy layer alone must rebuild the six token
// streams, and the LZ layer must turn those streams back into the input.

#include <cstddef>
#include <cstdint>
#include <vector>

#include "dglz_test_support.hpp"
#include "digamma/codec/dglz/dglz.hpp"
#include "digamma/codec/detail/dglz/token_block.hpp"
#include "digamma/codec/detail/lz/decoder.hpp"
#include "digamma/codec/detail/lz/streams.hpp"

namespace {

using dglz_test::compress_ok;
using dglz_test::Config;
using dglz_test::layout_of;
using dglz_test::load_u32;
using dglz_test::mixed_bytes;
using dglz_test::Status;
using dglz_test::text_bytes;
using digamma::codec::dglz::decode_token_streams;
using digamma::codec::dglz::TokenBlock;
using digamma::codec::lz::decode_from_streams;
using digamma::codec::lz::kStreamCount;
using digamma::codec::lz::StreamIndex;

void check_seam(const std::vector<std::byte>& data, std::uint32_t lanes) {
    Config config;
    config.lanes = lanes;
    const std::vector<std::byte> payload = compress_ok(data, config);

    TokenBlock block;
    REQUIRE_EQ(decode_token_streams(payload, static_cast<std::uint32_t>(data.size()), lanes, block), Status::kOk);
    REQUIRE_EQ(block.header.uncompressed_size, static_cast<std::uint32_t>(data.size()));

    // Every stream's segment table adds up to the stream itself.
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        const auto stream = static_cast<StreamIndex>(index);
        std::uint64_t total = 0;
        for (const std::uint32_t size : block.streams.segments(stream)) {
            total += size;
        }
        REQUIRE_EQ(static_cast<std::uint64_t>(block.streams.view(stream).size()), total);
    }

    const std::vector<std::byte> rebuilt = decode_from_streams(block.streams, block.header);
    REQUIRE_EQ(rebuilt.size(), data.size());
    REQUIRE(rebuilt == data);
}

}  // namespace

TEST(seam_streams_rebuild_input) {
    check_seam(mixed_bytes(), 8);
    check_seam(text_bytes(70000), 1);
    check_seam(text_bytes(70000), 8);
}

TEST(seam_reconstruct_matches_decode_from_streams) {
    // reconstruct() is the status-returning wrapper of the LZ stage: it must
    // agree with decode_from_streams on a valid block and map format errors.
    const std::vector<std::byte> data = mixed_bytes();
    const Config config;
    const std::vector<std::byte> payload = compress_ok(data, config);

    TokenBlock block;
    REQUIRE_EQ(decode_token_streams(payload, static_cast<std::uint32_t>(data.size()), config, block),
               Status::kOk);
    std::vector<std::byte> rebuilt;
    REQUIRE_EQ(digamma::codec::dglz::reconstruct(block, rebuilt), Status::kOk);
    REQUIRE_EQ(rebuilt, decode_from_streams(block.streams, block.header));
    REQUIRE(rebuilt == data);

    // A token stream shorter than its tokens claim is a truncated payload,
    // reported as a status instead of an exception.
    TokenBlock broken = block;
    broken.streams.stream(StreamIndex::kLit).pop_back();
    std::vector<std::byte> ignored;
    REQUIRE_EQ(digamma::codec::dglz::reconstruct(broken, ignored), Status::kTruncated);

    // The window limit is forwarded to the LZ stage, like decompress() does:
    // one byte of history cannot satisfy the block's matches.
    std::vector<std::byte> limited;
    REQUIRE_EQ(digamma::codec::dglz::reconstruct(block, limited, 1), Status::kCorrupt);
}

TEST(seam_directory_matches_decoded_streams) {
    const std::vector<std::byte> data = text_bytes(150000);
    const Config config;
    const std::vector<std::byte> payload = compress_ok(data, config);
    const dglz_test::Layout layout = layout_of(payload);
    REQUIRE(layout.entry_count > 0);

    TokenBlock block;
    REQUIRE_EQ(decode_token_streams(payload, static_cast<std::uint32_t>(data.size()), config.lanes, block),
               Status::kOk);

    std::size_t entry = 0;
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if ((layout.stream_mask & static_cast<std::uint8_t>(1u << index)) == 0) {
            continue;
        }
        std::uint64_t raw_total = 0;
        for (std::uint32_t segment = 0; segment < layout.num_segments; ++segment) {
            raw_total += load_u32(payload, layout.directory_offset + entry * 8);
            ++entry;
        }
        REQUIRE_EQ(raw_total, static_cast<std::uint64_t>(block.streams.view(static_cast<StreamIndex>(index)).size()));
    }
    REQUIRE_EQ(entry, layout.entry_count);
}
