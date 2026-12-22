// CompressStream: block boundaries, chunking determinism, drain semantics,
// limits and the noexcept/move contracts.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "stream_test_support.hpp"

namespace {

using namespace stream_test;

// Every emitted block decodes to exactly the matching input slice.
void check_blocks(std::span<const std::byte> data, std::uint32_t block_size, std::uint8_t codec_id,
                  const std::vector<CollectedBlock>& blocks) {
    const std::size_t expected_count = data.empty() ? 0 : (data.size() + block_size - 1) / block_size;
    REQUIRE_EQ(blocks.size(), expected_count);
    std::size_t offset = 0;
    for (const CollectedBlock& block : blocks) {
        const std::size_t size = std::min<std::size_t>(block_size, data.size() - offset);
        REQUIRE_EQ(block.uncompressed_size, static_cast<std::uint32_t>(size));
        const std::vector<std::byte> decoded = decode_block(codec_id, block.payload, block.uncompressed_size);
        REQUIRE_EQ(decoded.size(), size);
        REQUIRE(std::equal(decoded.begin(), decoded.end(), data.begin() + static_cast<std::ptrdiff_t>(offset)));
        offset += size;
    }
    REQUIRE_EQ(offset, data.size());
}

// Pushes everything while draining the emitted blocks; returns the first error.
Status feed(CompressStream& stream, std::span<const std::byte> data) {
    std::size_t offset = 0;
    while (offset < data.size()) {
        std::size_t consumed = 0;
        const Status status = stream.push(std::span<const std::byte>(data).subspan(offset), consumed);
        if (status != Status::kOk) {
            return status;
        }
        offset += consumed;
        bool delivered = false;
        StreamBlock block;
        while (stream.next(block)) {
            delivered = true;
        }
        if (consumed == 0 && !delivered) {
            return Status::kInvalid;  // would be an endless loop
        }
    }
    return Status::kOk;
}

}  // namespace

TEST(compress_empty_input) {
    for (const std::uint8_t codec : kCodecs) {
        CompressStream stream = make_compressor(codec, 1024);
        std::size_t consumed = 7;
        REQUIRE_EQ(stream.push({}, consumed), Status::kOk);
        REQUIRE_EQ(consumed, std::size_t{0});
        REQUIRE_EQ(stream.finish(), Status::kOk);
        StreamBlock block;
        REQUIRE(!stream.next(block));
        REQUIRE_EQ(stream.total_in(), std::uint64_t{0});
        REQUIRE_EQ(stream.total_out(), std::uint64_t{0});
    }
}

TEST(compress_block_boundaries) {
    constexpr std::uint32_t kBlock = 4096;
    const std::vector<std::byte> data = text_bytes(2 * kBlock + 1);
    for (const std::uint8_t codec : kCodecs) {
        for (const std::size_t size :
             {std::size_t{0}, std::size_t{1}, std::size_t{kBlock - 1}, std::size_t{kBlock},
              std::size_t{kBlock + 1}, std::size_t{2 * kBlock + 1}}) {
            const std::span<const std::byte> input(data.data(), size);
            CompressStream stream = make_compressor(codec, kBlock);
            check_blocks(input, kBlock, codec, compress_blocks(input, stream));
        }
    }
}

TEST(compress_hundred_blocks) {
    constexpr std::uint32_t kBlock = 16u << 10;
    const std::vector<std::byte> data = text_bytes(100 * kBlock);
    for (const std::uint8_t codec : kCodecs) {
        CompressStream stream = make_compressor(codec, kBlock);
        const std::vector<CollectedBlock> blocks = compress_blocks(data, stream);
        REQUIRE_EQ(blocks.size(), std::size_t{100});
        std::size_t offset = 0;
        for (const CollectedBlock& block : blocks) {
            REQUIRE_EQ(block.uncompressed_size, kBlock);
            const std::vector<std::byte> decoded = decode_block(codec, block.payload, kBlock);
            REQUIRE(std::equal(decoded.begin(), decoded.end(),
                               data.begin() + static_cast<std::ptrdiff_t>(offset)));
            offset += kBlock;
        }
    }
}

TEST(compress_block_size_one) {
    const std::vector<std::byte> data = text_bytes(6);
    for (const std::uint8_t codec : kCodecs) {
        CompressStream stream = make_compressor(codec, 1);
        const std::vector<CollectedBlock> blocks = compress_blocks(data, stream);
        REQUIRE_EQ(blocks.size(), data.size());
        for (std::size_t index = 0; index < blocks.size(); ++index) {
            REQUIRE_EQ(blocks[index].uncompressed_size, std::uint32_t{1});
            const std::vector<std::byte> decoded =
                decode_block(codec, blocks[index].payload, blocks[index].uncompressed_size);
            REQUIRE_EQ(decoded.size(), std::size_t{1});
            REQUIRE_EQ(decoded[0], data[index]);
        }
    }
}

TEST(compress_block_size_equals_max) {
    constexpr std::uint32_t kMax = 64u << 10;
    StreamLimits limits;
    limits.max_block_size = kMax;
    const std::vector<std::byte> data = mixed_bytes(kMax / 2, kMax / 2);
    REQUIRE_EQ(data.size(), std::size_t{kMax});
    for (const std::uint8_t codec : kCodecs) {
        CompressStream stream = make_compressor(codec, kMax, limits);
        const std::vector<CollectedBlock> blocks = compress_blocks(data, stream);
        REQUIRE_EQ(blocks.size(), std::size_t{1});
        REQUIRE_EQ(blocks[0].uncompressed_size, kMax);
        const std::vector<std::byte> decoded = decode_block(codec, blocks[0].payload, kMax);
        REQUIRE(decoded == data);
    }
}

TEST(compress_chunking_is_deterministic) {
    constexpr std::uint32_t kBlock = 4096;
    const std::vector<std::byte> data = mixed_bytes(3 * kBlock, 2 * kBlock + 17);
    for (const std::uint8_t codec : kCodecs) {
        CompressStream whole = make_compressor(codec, kBlock);
        const std::vector<std::byte> reference = compress_all(data, whole);

        std::vector<std::size_t> chunks{std::size_t{1},      std::size_t{3},
                                       std::size_t{7},      std::size_t{4096},
                                       std::size_t{kBlock - 1}, std::size_t{kBlock},
                                       std::size_t{kBlock + 1}};
        // Pseudo-random chunking.
        std::uint32_t state = 0xC0FFEEu;
        std::size_t random_total = 0;
        while (random_total < data.size()) {
            state = state * 1664525u + 1013904223u;
            const std::size_t chunk = 1 + state % 5000;
            chunks.push_back(chunk);
            random_total += chunk;
        }
        for (const std::size_t chunk : chunks) {
            CompressStream stream = make_compressor(codec, kBlock);
            REQUIRE(compress_all(data, stream, chunk) == reference);
        }
    }
}

TEST(compress_drains_before_pushing_more) {
    CompressStream stream = make_compressor(kCodecDglz, 4);
    const std::vector<std::byte> data = text_bytes(10);
    std::size_t consumed = 0;
    REQUIRE_EQ(stream.push(data, consumed), Status::kOk);
    REQUIRE_EQ(consumed, std::size_t{4});  // one block was encoded

    // A pending block makes push a no-op: kOk with consumed == 0.
    REQUIRE_EQ(stream.push(std::span<const std::byte>(data).subspan(consumed), consumed), Status::kOk);
    REQUIRE_EQ(consumed, std::size_t{0});

    StreamBlock block;
    REQUIRE(stream.next(block));
    REQUIRE_EQ(block.uncompressed_size, std::uint32_t{4});
    REQUIRE(!stream.next(block));

    // After draining, the stream continues where it stopped.
    std::size_t second = 0;
    REQUIRE_EQ(stream.push(std::span<const std::byte>(data).subspan(4), second), Status::kOk);
    REQUIRE_EQ(second, std::size_t{4});
}

TEST(compress_flush_and_finish) {
    CompressStream stream = make_compressor(kCodecDglz2, 64);
    const std::vector<std::byte> data = text_bytes(20);
    std::size_t consumed = 0;
    REQUIRE_EQ(stream.push(std::span<const std::byte>(data).subspan(0, 5), consumed), Status::kOk);
    REQUIRE_EQ(consumed, std::size_t{5});
    StreamBlock block;
    REQUIRE(!stream.next(block));

    REQUIRE_EQ(stream.flush(), Status::kOk);
    REQUIRE_EQ(stream.finish(), Status::kInvalid);  // the flushed block is pending
    REQUIRE(stream.next(block));
    REQUIRE_EQ(block.uncompressed_size, std::uint32_t{5});
    const std::vector<std::byte> first = decode_block(kCodecDglz2, block.payload, block.uncompressed_size);
    REQUIRE(std::equal(first.begin(), first.end(), data.begin()));

    // flush() ends a block but the stream keeps accepting input.
    REQUIRE_EQ(stream.push(std::span<const std::byte>(data).subspan(5), consumed), Status::kOk);
    REQUIRE_EQ(consumed, data.size() - 5);
    REQUIRE_EQ(stream.finish(), Status::kOk);
    REQUIRE(stream.next(block));
    REQUIRE_EQ(block.uncompressed_size, static_cast<std::uint32_t>(data.size() - 5));
    const std::vector<std::byte> second = decode_block(kCodecDglz2, block.payload, block.uncompressed_size);
    REQUIRE(std::equal(second.begin(), second.end(), data.begin() + 5));

    REQUIRE_EQ(stream.finish(), Status::kOk);
    REQUIRE_EQ(stream.push(data, consumed), Status::kInvalid);
    REQUIRE_EQ(stream.flush(), Status::kInvalid);
}

TEST(compress_limits) {
    const std::vector<std::byte> data = text_bytes(100);

    // Block size above the safe block-size limit: the configuration is bad.
    {
        StreamLimits limits;
        limits.max_block_size = 16;
        CompressStream stream = make_compressor(kCodecDglz, 32, limits);
        std::size_t consumed = 0;
        REQUIRE_EQ(stream.push(data, consumed), Status::kInvalid);
        REQUIRE_EQ(stream.status(), Status::kInvalid);
        REQUIRE_EQ(stream.push(data, consumed), Status::kInvalid);  // sticky
    }
    // Zero block size.
    {
        CompressStream stream = make_compressor(kCodecDglz, 0);
        std::size_t consumed = 0;
        REQUIRE_EQ(stream.push(data, consumed), Status::kInvalid);
    }
    // max_total_in.
    {
        StreamLimits limits;
        limits.max_total_in = 10;
        CompressStream stream = make_compressor(kCodecDglz, 4, limits);
        REQUIRE_EQ(feed(stream, std::span<const std::byte>(data).subspan(0, 10)), Status::kOk);
        REQUIRE_EQ(feed(stream, std::span<const std::byte>(data).subspan(10, 1)), Status::kInvalid);
    }
    // max_total_out and max_block_payload, measured from a real payload.
    std::size_t payload_size = 0;
    {
        CompressStream probe = make_compressor(kCodecDglz, 4);
        const std::vector<CollectedBlock> blocks = compress_blocks(text_bytes(4), probe);
        REQUIRE_EQ(blocks.size(), std::size_t{1});
        payload_size = blocks[0].payload.size();
    }
    for (const bool block_payload : {false, true}) {
        StreamLimits limits;
        if (block_payload) {
            limits.max_block_payload = payload_size - 1;
        } else {
            limits.max_total_out = payload_size - 1;
        }
        CompressStream stream = make_compressor(kCodecDglz, 4, limits);
        std::size_t consumed = 0;
        REQUIRE_EQ(stream.push(text_bytes(4), consumed), Status::kInvalid);
    }
    // expected_total_out is checked by finish().
    {
        CompressStream probe = make_compressor(kCodecDglz, 16);
        const std::vector<std::byte> reference = compress_all(data, probe);
        StreamLimits limits;
        limits.expected_total_out = reference.size();
        CompressStream stream = make_compressor(kCodecDglz, 16, limits);
        REQUIRE(compress_all(data, stream) == reference);

        StreamLimits wrong;
        for (const std::uint64_t expected : {static_cast<std::uint64_t>(reference.size() - 1),
                                            static_cast<std::uint64_t>(reference.size() + 1)}) {
            wrong.expected_total_out = expected;
            CompressStream bad = make_compressor(kCodecDglz, 16, wrong);
            REQUIRE_EQ(feed(bad, data), Status::kOk);
            REQUIRE_EQ(bad.finish(), Status::kInvalid);
        }
    }
}

TEST(compress_bad_config_is_reported_by_the_first_call) {
    dglz2::Config config;
    config.lanes = 0;
    CompressStream stream(config, 16);
    std::size_t consumed = 0;
    REQUIRE_EQ(stream.push(text_bytes(4), consumed), Status::kInvalid);
    REQUIRE_EQ(stream.status(), Status::kInvalid);
}

TEST(compress_move_keeps_the_buffered_bytes) {
    const std::vector<std::byte> data = text_bytes(1000);
    CompressStream first = make_compressor(kCodecDglz2, 64);
    std::size_t consumed = 0;
    REQUIRE_EQ(first.push(std::span<const std::byte>(data).subspan(0, 30), consumed), Status::kOk);
    REQUIRE_EQ(consumed, std::size_t{30});

    CompressStream second = std::move(first);
    const std::vector<CollectedBlock> blocks = compress_blocks(std::span<const std::byte>(data).subspan(30), second);
    REQUIRE(!blocks.empty());
    REQUIRE_EQ(blocks[0].uncompressed_size, std::uint32_t{64});  // 30 buffered + 34 new
    std::vector<std::byte> decoded;
    for (const CollectedBlock& block : blocks) {
        const std::vector<std::byte> part = decode_block(kCodecDglz2, block.payload, block.uncompressed_size);
        decoded.insert(decoded.end(), part.begin(), part.end());
    }
    REQUIRE(decoded == data);
}

TEST(compress_instances_are_independent) {
    const std::vector<std::byte> left = text_bytes(500);
    const std::vector<std::byte> right = random_bytes(500, 7);
    CompressStream a = make_compressor(kCodecDglz, 32);
    CompressStream b = make_compressor(kCodecDglz2, 48);
    std::vector<std::byte> out_a;
    std::vector<std::byte> out_b;
    std::size_t offset_a = 0;
    std::size_t offset_b = 0;
    const auto drain = [](CompressStream& stream, std::vector<std::byte>& out) {
        StreamBlock block;
        while (stream.next(block)) {
            out.insert(out.end(), block.payload.begin(), block.payload.end());
        }
    };
    while (offset_a < left.size() || offset_b < right.size()) {
        if (offset_a < left.size()) {
            const std::size_t chunk = std::min<std::size_t>(7, left.size() - offset_a);
            std::size_t consumed = 0;
            REQUIRE_EQ(a.push(std::span<const std::byte>(left).subspan(offset_a, chunk), consumed),
                       Status::kOk);
            offset_a += consumed;
            drain(a, out_a);
        }
        if (offset_b < right.size()) {
            const std::size_t chunk = std::min<std::size_t>(11, right.size() - offset_b);
            std::size_t consumed = 0;
            REQUIRE_EQ(b.push(std::span<const std::byte>(right).subspan(offset_b, chunk), consumed),
                       Status::kOk);
            offset_b += consumed;
            drain(b, out_b);
        }
    }
    REQUIRE_EQ(a.finish(), Status::kOk);
    REQUIRE_EQ(b.finish(), Status::kOk);
    drain(a, out_a);
    drain(b, out_b);

    CompressStream reference_a = make_compressor(kCodecDglz, 32);
    CompressStream reference_b = make_compressor(kCodecDglz2, 48);
    REQUIRE(out_a == compress_all(left, reference_a));
    REQUIRE(out_b == compress_all(right, reference_b));
}

TEST(compress_move_assignment_and_pending_block) {
    const std::vector<std::byte> data = text_bytes(200);
    CompressStream source = make_compressor(kCodecDglz, 16);
    std::size_t consumed = 0;
    REQUIRE_EQ(source.push(data, consumed), Status::kOk);
    REQUIRE_EQ(consumed, std::size_t{16});  // one block is pending

    CompressStream target = make_compressor(kCodecDglz2, 32);
    target = std::move(source);
    REQUIRE_EQ(target.codec_id(), kCodecDglz);
    REQUIRE_EQ(target.block_size(), std::uint32_t{16});

    StreamBlock block;
    REQUIRE(target.next(block));  // the pending block survived the move
    REQUIRE_EQ(block.uncompressed_size, std::uint32_t{16});

    // The moved-from stream was reset: no stale pending block, zero totals,
    // and it is reusable.
    REQUIRE(!source.next(block));
    REQUIRE_EQ(source.total_in(), std::uint64_t{0});
    REQUIRE_EQ(source.total_out(), std::uint64_t{0});
    REQUIRE_EQ(source.status(), Status::kOk);
    std::size_t more = 0;
    REQUIRE_EQ(source.push(data, more), Status::kOk);
    REQUIRE(source.next(block));
}

TEST(compress_limit_boundaries_are_inclusive) {
    const std::vector<std::byte> data = text_bytes(37);
    // max_total_in equal to the input size is allowed.
    {
        StreamLimits limits;
        limits.max_total_in = data.size();
        CompressStream stream = make_compressor(kCodecDglz2, 8, limits);
        REQUIRE_EQ(feed(stream, data), Status::kOk);
        REQUIRE_EQ(stream.finish(), Status::kOk);
    }
    // max_total_out / max_block_payload equal to the payload size are allowed.
    std::size_t payload_size = 0;
    {
        CompressStream probe = make_compressor(kCodecDglz2, 8);
        const std::vector<CollectedBlock> blocks = compress_blocks(text_bytes(8), probe);
        REQUIRE_EQ(blocks.size(), std::size_t{1});
        payload_size = blocks[0].payload.size();
    }
    for (const bool block_payload : {false, true}) {
        StreamLimits limits;
        if (block_payload) {
            limits.max_block_payload = payload_size;
        } else {
            limits.max_total_out = payload_size;
        }
        CompressStream stream = make_compressor(kCodecDglz2, 8, limits);
        std::size_t consumed = 0;
        REQUIRE_EQ(stream.push(text_bytes(8), consumed), Status::kOk);
        REQUIRE_EQ(consumed, std::size_t{8});
        StreamBlock block;
        REQUIRE(stream.next(block));
    }
}

TEST(compress_accessors) {
    CompressStream stream = make_compressor(kCodecDglz2, 64);
    REQUIRE_EQ(stream.codec_id(), kCodecDglz2);
    REQUIRE_EQ(stream.block_size(), std::uint32_t{64});
    REQUIRE_EQ(stream.status(), Status::kOk);
    REQUIRE_EQ(stream.total_in(), std::uint64_t{0});
    REQUIRE_EQ(stream.total_out(), std::uint64_t{0});

    const std::vector<std::byte> data = text_bytes(100);
    std::size_t consumed = 0;
    REQUIRE_EQ(stream.push(data, consumed), Status::kOk);
    REQUIRE_EQ(stream.total_in(), static_cast<std::uint64_t>(consumed));
    StreamBlock block;
    REQUIRE(stream.next(block));
    REQUIRE_EQ(stream.total_out(), static_cast<std::uint64_t>(block.payload.size()));
    REQUIRE_EQ(stream.status(), Status::kOk);
}

TEST(compress_reports_consumed_on_failure) {
    // The block was accepted, then encoding it failed: consumed still counts it.
    StreamLimits limits;
    limits.max_block_payload = 1;  // any real payload is larger
    CompressStream stream = make_compressor(kCodecDglz, 4, limits);
    std::size_t consumed = 0;
    REQUIRE_EQ(stream.push(text_bytes(4), consumed), Status::kInvalid);
    REQUIRE_EQ(consumed, std::size_t{4});
    REQUIRE_EQ(stream.status(), Status::kInvalid);
}

TEST(compress_is_noexcept_and_move_only) {
    using const_span = std::span<const std::byte>;
    static_assert(noexcept(CompressStream()));
    static_assert(noexcept(CompressStream(std::declval<const dglz::Config&>())));
    static_assert(noexcept(CompressStream(std::declval<const dglz2::Config&>())));
    static_assert(noexcept(std::declval<CompressStream&>().push(std::declval<const_span>(),
                                                               std::declval<std::size_t&>())));
    static_assert(noexcept(std::declval<CompressStream&>().flush()));
    static_assert(noexcept(std::declval<CompressStream&>().finish()));
    static_assert(noexcept(std::declval<CompressStream&>().next(std::declval<StreamBlock&>())));
    static_assert(std::is_nothrow_move_constructible_v<CompressStream>);
    static_assert(std::is_nothrow_move_assignable_v<CompressStream>);
    static_assert(!std::is_copy_constructible_v<CompressStream>);
}
