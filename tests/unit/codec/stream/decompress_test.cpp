// DecompressStream: block boundary discovery, retry semantics, STORE via
// push_block, limits, truncation/corruption handling and the noexcept/move
// contracts.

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

constexpr std::uint8_t kCodecs[] = {kCodecDglz, kCodecDglz2};

struct Attempt {
    Status status = Status::kOk;
    std::vector<std::byte> output;
};

// Feeds the whole byte string and decodes every pending block; never asserts,
// so error cases can inspect the status.
Attempt attempt_decode(std::span<const std::byte> bytes, DecompressStream& stream) {
    Attempt attempt;
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        std::size_t consumed = 0;
        const Status status = stream.push(bytes.subspan(offset), consumed);
        if (status != Status::kOk) {
            attempt.status = status;
            return attempt;
        }
        offset += consumed;
        for (;;) {
            const std::uint32_t size = stream.pending_size();
            std::vector<std::byte> buffer(size);
            std::size_t written = 0;
            const Status next_status = stream.next(buffer, written);
            if (next_status != Status::kOk) {
                attempt.status = next_status;
                return attempt;
            }
            if (written == 0) {
                break;
            }
            attempt.output.insert(attempt.output.end(), buffer.begin(),
                                  buffer.begin() + static_cast<std::ptrdiff_t>(written));
        }
        if (consumed == 0 && stream.pending_size() == 0) {
            attempt.status = Status::kInvalid;  // would be an endless loop
            return attempt;
        }
    }
    attempt.status = stream.finish();
    return attempt;
}

}  // namespace

TEST(decompress_empty_stream) {
    for (const std::uint8_t codec : kCodecs) {
        DecompressStream stream = make_decoder(codec);
        std::size_t consumed = 9;
        REQUIRE_EQ(stream.push({}, consumed), Status::kOk);
        REQUIRE_EQ(consumed, std::size_t{0});
        REQUIRE_EQ(stream.pending_size(), std::uint32_t{0});
        std::vector<std::byte> out(4);
        std::size_t written = 3;
        REQUIRE_EQ(stream.next(out, written), Status::kOk);
        REQUIRE_EQ(written, std::size_t{0});
        REQUIRE_EQ(stream.finish(), Status::kOk);
    }
}

TEST(decompress_roundtrip_boundaries) {
    constexpr std::uint32_t kBlock = 4096;
    const std::vector<std::byte> data = mixed_bytes(2 * kBlock, 2 * kBlock + 5);
    for (const std::uint8_t codec : kCodecs) {
        for (const std::size_t size :
             {std::size_t{0}, std::size_t{1}, std::size_t{kBlock - 1}, std::size_t{kBlock},
              std::size_t{kBlock + 1}, std::size_t{2 * kBlock + 5}}) {
            const std::span<const std::byte> input(data.data(), size);
            const std::vector<std::byte> stream_bytes = encode_stream(input, codec, kBlock);
            for (const std::size_t chunk : {kAll, std::size_t{1}, std::size_t{3}, std::size_t{7},
                                           std::size_t{kBlock - 1}, std::size_t{kBlock},
                                           std::size_t{kBlock + 1}}) {
                DecompressStream decoder = make_decoder(codec);
                REQUIRE(decompress_all(stream_bytes, decoder, chunk) == std::vector<std::byte>(input.begin(), input.end()));
            }
        }
    }
}

TEST(decompress_next_buffer_sizes) {
    const std::vector<std::byte> data = mixed_bytes(3000, 3000);
    const std::uint32_t size = static_cast<std::uint32_t>(data.size());
    const std::vector<std::byte> one_block = encode_stream(data, kCodecDglz, 1u << 20);
    DecompressStream decoder = make_decoder(kCodecDglz);

    std::size_t consumed = 0;
    REQUIRE_EQ(decoder.push(one_block, consumed), Status::kOk);
    REQUIRE_EQ(consumed, one_block.size());
    const std::uint32_t pending = decoder.pending_size();
    REQUIRE_EQ(pending, size);

    // Too small: kInvalid with the required size; the stream stays intact.
    std::vector<std::byte> small(pending - 1);
    std::size_t written = 0;
    REQUIRE_EQ(decoder.next(small, written), Status::kInvalid);
    REQUIRE_EQ(written, pending);
    REQUIRE_EQ(decoder.pending_size(), pending);
    REQUIRE_EQ(decoder.status(), Status::kOk);  // the retry is not sticky

    // Exact buffer.
    std::vector<std::byte> exact(pending);
    REQUIRE_EQ(decoder.next(exact, written), Status::kOk);
    REQUIRE_EQ(written, pending);
    REQUIRE(exact == data);

    // Larger buffer for the second block of a two-block stream.
    const std::vector<std::byte> two_blocks = encode_stream(data, kCodecDglz, 3000);
    REQUIRE_EQ(decoder.push(two_blocks, consumed), Status::kOk);  // first block
    std::vector<std::byte> first(decoder.pending_size());
    REQUIRE_EQ(decoder.next(first, written), Status::kOk);
    REQUIRE_EQ(decoder.push(std::span<const std::byte>(two_blocks).subspan(consumed), consumed), Status::kOk);
    const std::uint32_t second = decoder.pending_size();
    REQUIRE_EQ(second, size - static_cast<std::uint32_t>(first.size()));
    std::vector<std::byte> larger(second + 10);
    REQUIRE_EQ(decoder.next(larger, written), Status::kOk);
    REQUIRE_EQ(written, second);
    REQUIRE(std::equal(larger.begin(), larger.begin() + second,
                       data.begin() + static_cast<std::ptrdiff_t>(first.size())));
}

TEST(decompress_push_block_store) {
    const std::vector<std::byte> data = text_bytes(300);
    DecompressStream stream = make_decoder(kCodecStore);

    // STORE is not self-delimiting: ordinary pushes are refused, but without
    // poisoning the stream.
    std::size_t consumed = 0;
    REQUIRE_EQ(stream.push(data, consumed), Status::kUnsupported);
    REQUIRE_EQ(stream.status(), Status::kOk);

    REQUIRE_EQ(stream.push_block(data, static_cast<std::uint32_t>(data.size())), Status::kOk);
    REQUIRE_EQ(stream.pending_size(), static_cast<std::uint32_t>(data.size()));
    // A second block while one is pending is refused.
    REQUIRE_EQ(stream.push_block(data, static_cast<std::uint32_t>(data.size())), Status::kInvalid);

    std::vector<std::byte> out(data.size());
    std::size_t written = 0;
    REQUIRE_EQ(stream.next(out, written), Status::kOk);
    REQUIRE_EQ(written, data.size());
    REQUIRE(out == data);

    // An empty STORE block is legal.
    REQUIRE_EQ(stream.push_block({}, 0), Status::kOk);
    std::vector<std::byte> empty;
    REQUIRE_EQ(stream.next(empty, written), Status::kOk);
    REQUIRE_EQ(written, std::size_t{0});
    REQUIRE_EQ(stream.finish(), Status::kOk);

    // A length that disagrees with the payload is invalid.
    DecompressStream mismatched = make_decoder(kCodecStore);
    REQUIRE_EQ(mismatched.push_block(data, static_cast<std::uint32_t>(data.size() + 1)), Status::kInvalid);
}

TEST(decompress_push_block_dglz) {
    const std::vector<std::byte> data = mixed_bytes(2000, 2000);
    const std::uint32_t size = static_cast<std::uint32_t>(data.size());
    for (const std::uint8_t codec : kCodecs) {
        const std::vector<std::byte> stream_bytes = encode_stream(data, codec, 4096);
        {
            DecompressStream decoder = make_decoder(codec);
            REQUIRE_EQ(decoder.push_block(stream_bytes, size), Status::kOk);
            std::vector<std::byte> out(size);
            std::size_t written = 0;
            REQUIRE_EQ(decoder.next(out, written), Status::kOk);
            REQUIRE_EQ(written, data.size());
            REQUIRE(out == data);
        }
        {
            DecompressStream decoder = make_decoder(codec);
            REQUIRE_EQ(decoder.push_block(stream_bytes, size + 1), Status::kInvalid);
        }
        {
            DecompressStream decoder = make_decoder(codec);
            REQUIRE_EQ(decoder.push_block(std::span<const std::byte>(stream_bytes).first(stream_bytes.size() - 1),
                                          size),
                       Status::kTruncated);
        }
        {
            std::vector<std::byte> padded = stream_bytes;
            padded.push_back(std::byte{0});
            DecompressStream decoder = make_decoder(codec);
            REQUIRE_EQ(decoder.push_block(padded, size), Status::kCorrupt);
        }
    }
}

TEST(decompress_limits) {
    constexpr std::uint32_t kBlock = 4096;
    const std::vector<std::byte> data = text_bytes(3 * kBlock);
    const std::vector<std::byte> stream_bytes = encode_stream(data, kCodecDglz, kBlock);

    // max_block_size: the block header claims more than the limit allows.
    {
        StreamLimits limits;
        limits.max_block_size = kBlock - 1;
        DecompressStream decoder = make_decoder(kCodecDglz, limits);
        std::size_t consumed = 0;
        REQUIRE_EQ(decoder.push(stream_bytes, consumed), Status::kInvalid);
        REQUIRE_EQ(decoder.status(), Status::kInvalid);  // sticky
    }
    // max_total_in: one byte less than the stream.
    {
        StreamLimits limits;
        limits.max_total_in = stream_bytes.size() - 1;
        DecompressStream decoder = make_decoder(kCodecDglz, limits);
        REQUIRE_EQ(attempt_decode(stream_bytes, decoder).status, Status::kInvalid);
    }
    // max_total_out: one byte less than the first block.
    {
        StreamLimits limits;
        limits.max_total_out = kBlock - 1;
        DecompressStream decoder = make_decoder(kCodecDglz, limits);
        std::size_t consumed = 0;
        REQUIRE_EQ(decoder.push(stream_bytes, consumed), Status::kInvalid);
    }
    // max_block_payload: one byte less than the first payload.
    {
        CompressStream compressor = make_compressor(kCodecDglz, kBlock);
        const std::vector<CollectedBlock> blocks = compress_blocks(data, compressor);
        REQUIRE(!blocks.empty());
        StreamLimits limits;
        limits.max_block_payload = blocks[0].payload.size() - 1;
        DecompressStream decoder = make_decoder(kCodecDglz, limits);
        std::size_t consumed = 0;
        REQUIRE_EQ(decoder.push(stream_bytes, consumed), Status::kInvalid);
    }
    // expected_total_out: checked by finish().
    {
        StreamLimits limits;
        limits.expected_total_out = data.size();
        DecompressStream decoder = make_decoder(kCodecDglz, limits);
        REQUIRE(decompress_all(stream_bytes, decoder) == data);
    }
    {
        StreamLimits limits;
        limits.expected_total_out = data.size() + 1;
        DecompressStream decoder = make_decoder(kCodecDglz, limits);
        REQUIRE_EQ(attempt_decode(stream_bytes, decoder).status, Status::kInvalid);
    }
}

TEST(decompress_truncation_at_every_position) {
    const std::vector<std::byte> data = mixed_bytes(500, 500);
    for (const std::uint8_t codec : kCodecs) {
        const std::vector<std::byte> stream_bytes = encode_stream(data, codec, 1u << 20);
        REQUIRE(stream_bytes.size() > 16);
        for (std::size_t cut = 1; cut < stream_bytes.size(); ++cut) {
            DecompressStream decoder = make_decoder(codec);
            std::size_t consumed = 0;
            REQUIRE_EQ(decoder.push(std::span<const std::byte>(stream_bytes).first(cut), consumed), Status::kOk);
            REQUIRE_EQ(consumed, cut);
            REQUIRE_EQ(decoder.finish(), Status::kTruncated);
        }
    }
}

TEST(decompress_corruption_never_crashes) {
    const std::vector<std::byte> data = mixed_bytes(300, 300);
    for (const std::uint8_t codec : kCodecs) {
        const std::vector<std::byte> stream_bytes = encode_stream(data, codec, 4096);
        for (std::size_t position = 0; position < stream_bytes.size(); ++position) {
            std::vector<std::byte> damaged = stream_bytes;
            damaged[position] ^= std::byte{0xFF};
            DecompressStream decoder = make_decoder(codec);
            const Attempt attempt = attempt_decode(damaged, decoder);
            // Any status is allowed, but an error must be sticky and reported.
            if (attempt.status != Status::kOk) {
                REQUIRE_EQ(decoder.status(), attempt.status);
                std::size_t consumed = 0;
                REQUIRE_EQ(decoder.push({}, consumed), attempt.status);
                REQUIRE_EQ(decoder.finish(), attempt.status);
            }
        }
    }
}

TEST(decompress_trailing_garbage) {
    const std::vector<std::byte> data = text_bytes(500);
    for (const std::uint8_t codec : kCodecs) {
        std::vector<std::byte> padded = encode_stream(data, codec, 4096);
        const std::size_t stream_size = padded.size();
        padded.insert(padded.end(), 5, std::byte{0xAA});
        DecompressStream decoder = make_decoder(codec);
        std::size_t consumed = 0;
        REQUIRE_EQ(decoder.push(padded, consumed), Status::kOk);
        REQUIRE_EQ(consumed, stream_size);  // the block ends before the garbage
        std::vector<std::byte> out(data.size());
        std::size_t written = 0;
        REQUIRE_EQ(decoder.next(out, written), Status::kOk);
        REQUIRE(out == data);
        REQUIRE_EQ(decoder.push(std::span<const std::byte>(padded).subspan(stream_size), consumed), Status::kOk);
        REQUIRE_EQ(consumed, std::size_t{5});
        REQUIRE_EQ(decoder.finish(), Status::kTruncated);
    }
    // A 16-byte garbage tail is a complete but invalid header.
    {
        std::vector<std::byte> padded = encode_stream(data, kCodecDglz, 4096);
        const std::size_t stream_size = padded.size();
        padded.insert(padded.end(), 16, std::byte{0xAA});
        DecompressStream decoder = make_decoder(kCodecDglz);
        std::size_t consumed = 0;
        REQUIRE_EQ(decoder.push(padded, consumed), Status::kOk);
        REQUIRE_EQ(consumed, stream_size);
        std::vector<std::byte> out(data.size());
        std::size_t written = 0;
        REQUIRE_EQ(decoder.next(out, written), Status::kOk);
        REQUIRE_EQ(decoder.push(std::span<const std::byte>(padded).subspan(stream_size), consumed), Status::kInvalid);
    }
}

TEST(decompress_wrong_codec_is_rejected) {
    const std::vector<std::byte> data = text_bytes(200);
    const std::vector<std::byte> v1 = encode_stream(data, kCodecDglz, 4096);
    DecompressStream v2_decoder = make_decoder(kCodecDglz2);
    std::size_t consumed = 0;
    REQUIRE_EQ(v2_decoder.push(v1, consumed), Status::kInvalid);
    REQUIRE_EQ(v2_decoder.status(), Status::kInvalid);
}

TEST(decompress_constructor_paths) {
    const std::vector<std::byte> data = mixed_bytes(2000, 2000);
    for (const std::uint8_t codec : kCodecs) {
        std::vector<std::byte> params_bytes;
        if (codec == kCodecDglz2) {
            REQUIRE_EQ(dglz2::encode_params(dglz2::params_of(dglz2::Config{}), params_bytes), Status::kOk);
        } else {
            REQUIRE_EQ(dglz::encode_params(dglz::params_of(dglz::Config{}), params_bytes), Status::kOk);
        }
        DecompressStream decoder(codec, params_bytes);
        const std::vector<std::byte> stream_bytes = encode_stream(data, codec, 4096);
        REQUIRE(decompress_all(stream_bytes, decoder) == data);
    }
    // A short parameter block is truncated; an unknown codec id is unsupported.
    const std::vector<std::byte> short_params(10, std::byte{0});
    REQUIRE_EQ(DecompressStream(kCodecDglz, short_params).status(), Status::kTruncated);
    REQUIRE_EQ(DecompressStream(0x12, {}).status(), Status::kUnsupported);
    // STORE takes no parameters.
    dglz2::CodecParams params;
    std::vector<std::byte> encoded;
    REQUIRE_EQ(dglz2::encode_params(params, encoded), Status::kOk);
    REQUIRE_EQ(DecompressStream(kCodecStore, encoded).status(), Status::kInvalid);
}

TEST(decompress_move_keeps_the_state) {
    const std::vector<std::byte> data = mixed_bytes(2000, 2000);
    const std::vector<std::byte> stream_bytes = encode_stream(data, kCodecDglz2, 1024);
    DecompressStream first = make_decoder(kCodecDglz2);
    std::size_t consumed = 0;
    REQUIRE_EQ(first.push(stream_bytes, consumed), Status::kOk);
    REQUIRE(consumed > 0);
    REQUIRE(consumed < stream_bytes.size());  // only the first block was taken
    REQUIRE_EQ(first.pending_size(), std::uint32_t{1024});

    DecompressStream second = std::move(first);
    std::vector<std::byte> out(1024);
    std::size_t written = 0;
    REQUIRE_EQ(second.next(out, written), Status::kOk);
    REQUIRE(written == out.size());
    REQUIRE(std::equal(out.begin(), out.end(), data.begin()));
}

TEST(decompress_is_deterministic) {
    const std::vector<std::byte> data = mixed_bytes(2000, 1000);
    const std::vector<std::byte> stream_bytes = encode_stream(data, kCodecDglz2, 512);
    DecompressStream first = make_decoder(kCodecDglz2);
    DecompressStream second = make_decoder(kCodecDglz2);
    const std::vector<std::byte> a = decompress_all(stream_bytes, first, 7);
    const std::vector<std::byte> b = decompress_all(stream_bytes, second, 13);
    REQUIRE(a == data);
    REQUIRE(b == data);
}

TEST(decompress_instances_are_independent) {
    const std::vector<std::byte> left = mixed_bytes(1500, 1000);
    const std::vector<std::byte> right = rep_bytes(2500);
    const std::vector<std::byte> left_stream = encode_stream(left, kCodecDglz, 512);
    const std::vector<std::byte> right_stream = encode_stream(right, kCodecDglz2, 700);
    DecompressStream a = make_decoder(kCodecDglz);
    DecompressStream b = make_decoder(kCodecDglz2);

    std::vector<std::byte> out_a;
    std::vector<std::byte> out_b;
    const auto drain = [](DecompressStream& stream, std::vector<std::byte>& out) -> Status {
        for (;;) {
            const std::uint32_t size = stream.pending_size();
            std::vector<std::byte> buffer(size);
            std::size_t written = 0;
            const Status status = stream.next(buffer, written);
            if (status != Status::kOk) {
                return status;
            }
            if (written == 0) {
                return Status::kOk;
            }
            out.insert(out.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(written));
        }
    };
    std::size_t offset_a = 0;
    std::size_t offset_b = 0;
    while (offset_a < left_stream.size() || offset_b < right_stream.size()) {
        if (offset_a < left_stream.size()) {
            const std::size_t chunk = std::min<std::size_t>(9, left_stream.size() - offset_a);
            std::size_t consumed = 0;
            REQUIRE_EQ(a.push(std::span<const std::byte>(left_stream).subspan(offset_a, chunk), consumed),
                       Status::kOk);
            offset_a += consumed;
            REQUIRE_EQ(drain(a, out_a), Status::kOk);
        }
        if (offset_b < right_stream.size()) {
            const std::size_t chunk = std::min<std::size_t>(5, right_stream.size() - offset_b);
            std::size_t consumed = 0;
            REQUIRE_EQ(b.push(std::span<const std::byte>(right_stream).subspan(offset_b, chunk), consumed),
                       Status::kOk);
            offset_b += consumed;
            REQUIRE_EQ(drain(b, out_b), Status::kOk);
        }
    }
    REQUIRE_EQ(a.finish(), Status::kOk);
    REQUIRE_EQ(b.finish(), Status::kOk);
    REQUIRE(out_a == left);
    REQUIRE(out_b == right);
}

TEST(decompress_is_noexcept_and_move_only) {
    using const_span = std::span<const std::byte>;
    using byte_span = std::span<std::byte>;
    static_assert(noexcept(DecompressStream(std::declval<std::uint8_t>(), std::declval<const_span>())));
    static_assert(noexcept(DecompressStream(std::declval<const dglz::CodecParams&>())));
    static_assert(noexcept(DecompressStream(std::declval<const dglz2::CodecParams&>())));
    static_assert(noexcept(std::declval<DecompressStream&>().push(std::declval<const_span>(),
                                                                  std::declval<std::size_t&>())));
    static_assert(noexcept(std::declval<DecompressStream&>().push_block(std::declval<const_span>(),
                                                                        std::declval<std::uint32_t>())));
    static_assert(noexcept(std::declval<DecompressStream&>().next(std::declval<byte_span>(),
                                                                  std::declval<std::size_t&>())));
    static_assert(noexcept(std::declval<DecompressStream&>().finish()));
    static_assert(noexcept(std::declval<const DecompressStream&>().pending_size()));
    static_assert(std::is_nothrow_move_constructible_v<DecompressStream>);
    static_assert(std::is_nothrow_move_assignable_v<DecompressStream>);
    static_assert(!std::is_copy_constructible_v<DecompressStream>);
}
