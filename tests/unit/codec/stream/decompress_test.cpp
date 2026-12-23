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

#include "digamma/codec/detail/stream/block_prefix.hpp"
#include "stream_test_support.hpp"

namespace {

using namespace stream_test;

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

// Restores the process-wide decode memory cap after the test, also when a
// REQUIRE throws.
class ProcessLimitGuard {
public:
    ProcessLimitGuard() : previous_(decode_memory_limit()) {}
    ~ProcessLimitGuard() {
        set_decode_memory_limit(previous_);
    }
    ProcessLimitGuard(const ProcessLimitGuard&) = delete;
    ProcessLimitGuard& operator=(const ProcessLimitGuard&) = delete;

private:
    std::uint64_t previous_;
};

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

TEST(decompress_decode_memory_limit) {
    constexpr std::uint32_t kBlock = 16 * 1024;
    const std::vector<std::byte> data = text_bytes(kBlock);
    const std::vector<std::byte> stream_bytes = encode_stream(data, kCodecDglz2, kBlock);

    // A cap of one byte is below any block's estimated peak: the block is
    // refused with the status of every other limit violation.
    {
        StreamLimits limits;
        limits.max_decode_memory = 1;
        DecompressStream decoder = make_decoder(kCodecDglz2, limits);
        REQUIRE_EQ(attempt_decode(stream_bytes, decoder).status, Status::kInvalid);
    }
    // A generous cap changes nothing.
    {
        StreamLimits limits;
        limits.max_decode_memory = 64u << 20;
        DecompressStream decoder = make_decoder(kCodecDglz2, limits);
        REQUIRE(attempt_decode(stream_bytes, decoder).output == data);
    }
    // kNoLimit (the default) takes the process-wide default...
    {
        const ProcessLimitGuard guard;
        set_decode_memory_limit(1);
        DecompressStream decoder = make_decoder(kCodecDglz2);
        REQUIRE_EQ(attempt_decode(stream_bytes, decoder).status, Status::kInvalid);
        // ... while an explicit 0 disables the check even then.
        StreamLimits limits;
        limits.max_decode_memory = 0;
        DecompressStream unlimited = make_decoder(kCodecDglz2, limits);
        REQUIRE(attempt_decode(stream_bytes, unlimited).output == data);
    }
    // The guard restored the default.
    REQUIRE_EQ(decode_memory_limit(), std::uint64_t{0});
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
        std::size_t rejected = 0;
        for (std::size_t position = 0; position < stream_bytes.size(); ++position) {
            for (const int mode : {0, 1}) {  // 0: bit flip, 1: zeroed byte
                std::vector<std::byte> damaged = stream_bytes;
                if (mode == 0) {
                    damaged[position] ^= std::byte{0xFF};
                } else {
                    damaged[position] = std::byte{0};
                }
                DecompressStream decoder = make_decoder(codec);
                const Attempt attempt = attempt_decode(damaged, decoder);
                // Any status is allowed, but an error must be sticky and
                // reported...
                if (attempt.status != Status::kOk) {
                    ++rejected;
                    REQUIRE_EQ(decoder.status(), attempt.status);
                    std::size_t consumed = 0;
                    REQUIRE_EQ(decoder.push({}, consumed), attempt.status);
                    REQUIRE_EQ(decoder.finish(), attempt.status);
                } else if (position >= 16) {
                    // ... and a successful decode after a corruption outside the
                    // 16-byte header still honours the header's size field.
                    REQUIRE_EQ(attempt.output.size(), data.size());
                } else {
                    REQUIRE(attempt.output.size() <= (16u << 20));
                }
            }
        }
        // Oracle: corruption must actually be detected most of the time.
        REQUIRE(rejected > 0);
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

    // ... and the other direction: a v1 decoder on a v2 stream.
    const std::vector<std::byte> v2 = encode_stream(data, kCodecDglz2, 4096);
    DecompressStream v1_decoder = make_decoder(kCodecDglz);
    REQUIRE_EQ(v1_decoder.push(v2, consumed), Status::kInvalid);
    REQUIRE_EQ(v1_decoder.status(), Status::kInvalid);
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

TEST(decompress_is_independent_of_chunking) {
    const std::vector<std::byte> data = mixed_bytes(2000, 1000);
    const std::vector<std::byte> stream_bytes = encode_stream(data, kCodecDglz2, 512);
    DecompressStream first = make_decoder(kCodecDglz2);
    DecompressStream second = make_decoder(kCodecDglz2);
    const std::vector<std::byte> a = decompress_all(stream_bytes, first, 7);
    const std::vector<std::byte> b = decompress_all(stream_bytes, second, 13);
    REQUIRE(a == data);
    REQUIRE(b == data);
}

TEST(decompress_is_repeatable) {
    const std::vector<std::byte> data = mixed_bytes(2000, 1000);
    const std::vector<std::byte> stream_bytes = encode_stream(data, kCodecDglz, 512);
    // Same input, same chunking, two independent runs: byte-identical output.
    std::vector<std::byte> previous;
    for (int run = 0; run < 3; ++run) {
        DecompressStream decoder = make_decoder(kCodecDglz);
        const std::vector<std::byte> output = decompress_all(stream_bytes, decoder, 9);
        REQUIRE(output == data);
        if (run > 0) {
            REQUIRE(output == previous);
        }
        previous = output;
    }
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

namespace {

// Feeds exactly `count` bytes (draining decoded blocks); every byte of a valid
// prefix must be accepted.
void feed_exactly(DecompressStream& stream, std::span<const std::byte> bytes, std::size_t count) {
    std::size_t fed = 0;
    while (fed < count) {
        std::size_t consumed = 0;
        REQUIRE_EQ(stream.push(bytes.subspan(fed, count - fed), consumed), Status::kOk);
        fed += consumed;
        bool delivered = false;
        for (;;) {
            const std::uint32_t pending = stream.pending_size();
            std::vector<std::byte> buffer(pending);
            std::size_t written = 0;
            REQUIRE_EQ(stream.next(buffer, written), Status::kOk);
            if (written == 0) {
                break;
            }
            delivered = true;
        }
        REQUIRE(consumed != 0 || delivered);
    }
}

// Decodes one stream with an already-built decoder and checks the output.
void require_decodes(DecompressStream decoder, std::span<const std::byte> stream,
                     std::span<const std::byte> expected) {
    REQUIRE(decompress_all(stream, decoder) == std::vector<std::byte>(expected.begin(), expected.end()));
}

void check_v1_roundtrip(std::span<const std::byte> data, const dglz::Config& config) {
    const dglz::Result compressed = dglz::compress(data, config);
    REQUIRE_EQ(compressed.status, Status::kOk);
    const dglz::CodecParams params = dglz::params_of(config);
    std::vector<std::byte> encoded;
    REQUIRE_EQ(dglz::encode_params(params, encoded), Status::kOk);
    require_decodes(DecompressStream(params), compressed.bytes, data);
    require_decodes(DecompressStream(kCodecDglz, encoded), compressed.bytes, data);
}

void check_v2_roundtrip(std::span<const std::byte> data, const dglz2::Config& config) {
    const dglz2::Result compressed = dglz2::compress(data, config);
    REQUIRE_EQ(compressed.status, Status::kOk);
    const dglz2::CodecParams params = dglz2::params_of(config);
    std::vector<std::byte> encoded;
    REQUIRE_EQ(dglz2::encode_params(params, encoded), Status::kOk);
    require_decodes(DecompressStream(params), compressed.bytes, data);
    require_decodes(DecompressStream(kCodecDglz2, encoded), compressed.bytes, data);
}

}  // namespace

TEST(decompress_parameter_matrix) {
    const std::vector<std::byte> data = mixed_bytes(1200, 800);
    for (const std::uint32_t lanes : {1u, 4u, 32u}) {
        for (const std::uint8_t segment_shift : {std::uint8_t{0}, std::uint8_t{16}}) {
            dglz::Config config;
            config.lanes = lanes;
            config.segment_shift = segment_shift;
            check_v1_roundtrip(data, config);
        }
    }
    for (const bool rep : {false, true}) {
        for (const std::uint8_t lit_ctx_bits :
             {std::uint8_t{0}, std::uint8_t{3}, std::uint8_t{4}, std::uint8_t{8}}) {
            for (const std::uint8_t segment_shift : {std::uint8_t{0}, std::uint8_t{16}}) {
                dglz2::Config config;
                config.lanes = 4;
                config.rep = rep;
                config.lit_ctx_bits = lit_ctx_bits;
                config.segment_shift = segment_shift;
                config.adaptive = false;  // force the requested features
                check_v2_roundtrip(data, config);
            }
        }
    }
}

TEST(decompress_constructor_error_domains) {
    dglz::CodecParams v1;
    v1.version = 2;
    REQUIRE_EQ(DecompressStream(v1).status(), Status::kUnsupported);
    dglz2::CodecParams v2;
    v2.version = 1;
    REQUIRE_EQ(DecompressStream(v2).status(), Status::kUnsupported);
    dglz2::CodecParams slot;
    slot.dist_mode = 1;
    REQUIRE_EQ(DecompressStream(slot).status(), Status::kUnsupported);
    std::vector<std::byte> encoded;
    REQUIRE_EQ(dglz2::encode_params(slot, encoded), Status::kOk);
    REQUIRE_EQ(DecompressStream(kCodecDglz2, encoded).status(), Status::kUnsupported);
}

TEST(decompress_unknown_params_version_has_one_domain) {
    const std::vector<std::byte> data = text_bytes(3000);
    const dglz2::Result payload = dglz2::compress(data);
    REQUIRE_EQ(payload.status, Status::kOk);

    dglz2::CodecParams params = dglz2::params_of(dglz2::Config{});
    std::vector<std::byte> encoded;
    REQUIRE_EQ(dglz2::encode_params(params, encoded), Status::kOk);
    encoded[0] = std::byte{1};  // a version this build does not know
    params.version = 1;        // the same fields as the bytes above

    // The 24-byte block...
    dglz2::CodecParams parsed;
    REQUIRE_EQ(dglz2::decode_params(encoded, parsed), Status::kUnsupported);
    REQUIRE_EQ(DecompressStream(kCodecDglz2, encoded).status(), Status::kUnsupported);
    // ... and the same fields through every typed path.
    REQUIRE_EQ(DecompressStream(params).status(), Status::kUnsupported);
    REQUIRE_EQ(digamma::codec::detail::stream::scan_dglz2(payload.bytes, params, 16u << 20).status,
               digamma::codec::detail::stream::PrefixStatus::kUnsupported);
    REQUIRE_EQ(dglz2::decompress(payload.bytes, static_cast<std::uint32_t>(data.size()), params).status,
               Status::kUnsupported);
    std::vector<std::byte> out(data.size());
    REQUIRE_EQ(dglz2::decompress_into(payload.bytes, out, params), Status::kUnsupported);
}

TEST(decompress_lit_ctx_params_agree) {
    const std::vector<std::byte> data = text_bytes(4000);
    dglz2::Config plain_config;
    plain_config.adaptive = false;
    plain_config.rep = false;
    plain_config.lit_ctx_bits = 0;
    const dglz2::Result plain_payload = dglz2::compress(data, plain_config);
    REQUIRE_EQ(plain_payload.status, Status::kOk);
    // A decoder without LIT contexts accepts a payload that has none...
    DecompressStream plain = make_decoder(kCodecDglz2, {}, false);
    REQUIRE(decompress_all(plain_payload.bytes, plain) == data);

    // ... and rejects one that uses them when its params turn the feature off.
    dglz2::Config ctx_config;
    ctx_config.adaptive = false;
    ctx_config.lit_ctx_bits = 3;
    const dglz2::Result ctx_payload = dglz2::compress(data, ctx_config);
    REQUIRE_EQ(ctx_payload.status, Status::kOk);
    DecompressStream no_ctx = make_decoder(kCodecDglz2, {}, false);
    std::size_t consumed = 0;
    REQUIRE_EQ(no_ctx.push(ctx_payload.bytes, consumed), Status::kInvalid);
}

TEST(decompress_truncation_of_a_multi_block_stream) {
    constexpr std::uint32_t kBlock = 200;
    const std::vector<std::byte> data = mixed_bytes(300, 200);
    for (const std::uint8_t codec : kCodecs) {
        CompressStream compressor = make_compressor(codec, kBlock);
        const std::vector<CollectedBlock> blocks = compress_blocks(data, compressor);
        REQUIRE(blocks.size() >= 3);
        std::vector<std::byte> stream_bytes;
        std::vector<std::size_t> boundaries{0};
        for (const CollectedBlock& block : blocks) {
            stream_bytes.insert(stream_bytes.end(), block.payload.begin(), block.payload.end());
            boundaries.push_back(stream_bytes.size());
        }
        for (std::size_t cut = 0; cut <= stream_bytes.size(); ++cut) {
            DecompressStream decoder = make_decoder(codec);
            feed_exactly(decoder, stream_bytes, cut);
            const bool boundary = std::find(boundaries.begin(), boundaries.end(), cut) != boundaries.end();
            REQUIRE_EQ(decoder.finish(), boundary ? Status::kOk : Status::kTruncated);
        }
    }
}

TEST(decompress_state_transitions) {
    const std::vector<std::byte> data = text_bytes(400);
    const std::vector<std::byte> stream_bytes = encode_stream(data, kCodecDglz, 256);
    REQUIRE(stream_bytes.size() > 256);
    DecompressStream decoder = make_decoder(kCodecDglz);
    std::size_t consumed = 0;
    REQUIRE_EQ(decoder.push(stream_bytes, consumed), Status::kOk);
    REQUIRE(decoder.has_pending());

    // finish() while a block is pending: non-fatal kInvalid.
    REQUIRE_EQ(decoder.finish(), Status::kInvalid);
    REQUIRE_EQ(decoder.status(), Status::kOk);
    // push() while pending: kOk with consumed == 0.
    std::size_t zero = 7;
    REQUIRE_EQ(decoder.push(std::span<const std::byte>(stream_bytes).subspan(consumed), zero), Status::kOk);
    REQUIRE_EQ(zero, std::size_t{0});
    // push_block() while pending: non-fatal kInvalid.
    REQUIRE_EQ(decoder.push_block(data, static_cast<std::uint32_t>(data.size())), Status::kInvalid);
    REQUIRE_EQ(decoder.status(), Status::kOk);

    // Drain, then feed the rest.
    std::vector<std::byte> out(decoder.pending_size());
    std::size_t written = 0;
    REQUIRE_EQ(decoder.next(out, written), Status::kOk);
    REQUIRE_EQ(written, out.size());
    while (consumed < stream_bytes.size()) {
        std::size_t step = 0;
        REQUIRE_EQ(decoder.push(std::span<const std::byte>(stream_bytes).subspan(consumed), step), Status::kOk);
        consumed += step;
        for (;;) {
            std::vector<std::byte> buffer(decoder.pending_size());
            REQUIRE_EQ(decoder.next(buffer, written), Status::kOk);
            if (written == 0) {
                break;
            }
        }
    }
    REQUIRE_EQ(decoder.finish(), Status::kOk);

    // After finish(): push/push_block are kInvalid (non-fatal), next is a no-op.
    REQUIRE_EQ(decoder.push(stream_bytes, consumed), Status::kInvalid);
    REQUIRE_EQ(decoder.push_block(data, static_cast<std::uint32_t>(data.size())), Status::kInvalid);
    std::vector<std::byte> empty;
    written = 5;
    REQUIRE_EQ(decoder.next(empty, written), Status::kOk);
    REQUIRE_EQ(written, std::size_t{0});
    REQUIRE_EQ(decoder.status(), Status::kOk);
}

TEST(decompress_store_blocks_and_limits) {
    const std::vector<std::byte> block = text_bytes(100);
    const std::uint32_t size = static_cast<std::uint32_t>(block.size());
    // Several STORE blocks in sequence.
    {
        DecompressStream stream = make_decoder(kCodecStore);
        for (int index = 0; index < 3; ++index) {
            REQUIRE_EQ(stream.push_block(block, size), Status::kOk);
            REQUIRE(stream.has_pending());
            std::vector<std::byte> out(size);
            std::size_t written = 0;
            REQUIRE_EQ(stream.next(out, written), Status::kOk);
            REQUIRE_EQ(out, block);
        }
        REQUIRE_EQ(stream.finish(), Status::kOk);
        REQUIRE_EQ(stream.total_in(), std::uint64_t{3} * block.size());
        REQUIRE_EQ(stream.total_out(), std::uint64_t{3} * block.size());
    }
    // An empty STORE block: pending_size() is 0 but has_pending() is true.
    {
        DecompressStream stream = make_decoder(kCodecStore);
        REQUIRE_EQ(stream.push_block({}, 0), Status::kOk);
        REQUIRE_EQ(stream.pending_size(), std::uint32_t{0});
        REQUIRE_EQ(stream.has_pending(), true);
        std::vector<std::byte> out;
        std::size_t written = 5;
        REQUIRE_EQ(stream.next(out, written), Status::kOk);
        REQUIRE_EQ(written, std::size_t{0});
        REQUIRE_EQ(stream.has_pending(), false);
    }
    // Every limit around push_block; equality is allowed, one less is not.
    {
        StreamLimits limits;
        limits.max_total_in = block.size();
        DecompressStream stream = make_decoder(kCodecStore, limits);
        REQUIRE_EQ(stream.push_block(block, size), Status::kOk);
    }
    {
        StreamLimits limits;
        limits.max_total_in = block.size() - 1;
        DecompressStream stream = make_decoder(kCodecStore, limits);
        REQUIRE_EQ(stream.push_block(block, size), Status::kInvalid);
    }
    {
        StreamLimits limits;
        limits.max_total_out = block.size();
        DecompressStream stream = make_decoder(kCodecStore, limits);
        REQUIRE_EQ(stream.push_block(block, size), Status::kOk);
    }
    {
        StreamLimits limits;
        limits.max_total_out = block.size() - 1;
        DecompressStream stream = make_decoder(kCodecStore, limits);
        REQUIRE_EQ(stream.push_block(block, size), Status::kInvalid);
    }
    {
        StreamLimits limits;
        limits.max_block_payload = block.size() - 1;
        DecompressStream stream = make_decoder(kCodecStore, limits);
        REQUIRE_EQ(stream.push_block(block, size), Status::kInvalid);
    }
    {
        StreamLimits limits;
        limits.max_block_size = size - 1;
        DecompressStream stream = make_decoder(kCodecStore, limits);
        REQUIRE_EQ(stream.push_block(block, size), Status::kInvalid);
    }
    {
        StreamLimits limits;
        limits.expected_total_out = block.size();
        DecompressStream stream = make_decoder(kCodecStore, limits);
        REQUIRE_EQ(stream.push_block(block, size), Status::kOk);
        std::vector<std::byte> out(size);
        std::size_t written = 0;
        REQUIRE_EQ(stream.next(out, written), Status::kOk);
        REQUIRE_EQ(stream.finish(), Status::kOk);
    }
    {
        StreamLimits limits;
        limits.expected_total_out = block.size() - 1;
        DecompressStream stream = make_decoder(kCodecStore, limits);
        REQUIRE_EQ(stream.push_block(block, size), Status::kOk);
        std::vector<std::byte> out(size);
        std::size_t written = 0;
        REQUIRE_EQ(stream.next(out, written), Status::kOk);
        REQUIRE_EQ(stream.finish(), Status::kInvalid);
    }
    // A mismatched push_block is fatal.
    {
        DecompressStream stream = make_decoder(kCodecStore);
        REQUIRE_EQ(stream.push_block(block, size + 1), Status::kInvalid);
        REQUIRE_EQ(stream.status(), Status::kInvalid);
        REQUIRE_EQ(stream.push_block(block, size), Status::kInvalid);  // sticky
    }
}

TEST(decompress_limit_boundaries_are_inclusive) {
    constexpr std::uint32_t kBlock = 1024;
    const std::vector<std::byte> data = text_bytes(3 * kBlock);
    const std::vector<std::byte> stream_bytes = encode_stream(data, kCodecDglz2, kBlock);
    {
        StreamLimits limits;
        limits.max_block_size = kBlock;
        DecompressStream decoder = make_decoder(kCodecDglz2, limits);
        REQUIRE(decompress_all(stream_bytes, decoder) == data);
    }
    {
        StreamLimits limits;
        limits.max_total_in = stream_bytes.size();
        DecompressStream decoder = make_decoder(kCodecDglz2, limits);
        REQUIRE(decompress_all(stream_bytes, decoder) == data);
    }
    {
        StreamLimits limits;
        limits.max_total_out = data.size();
        DecompressStream decoder = make_decoder(kCodecDglz2, limits);
        REQUIRE(decompress_all(stream_bytes, decoder) == data);
    }
    {
        CompressStream compressor = make_compressor(kCodecDglz2, kBlock);
        const std::vector<CollectedBlock> blocks = compress_blocks(data, compressor);
        REQUIRE(!blocks.empty());
        std::size_t largest_payload = 0;
        for (const CollectedBlock& block : blocks) {
            largest_payload = std::max(largest_payload, block.payload.size());
        }
        StreamLimits limits;
        limits.max_block_payload = largest_payload;  // every block fits, none is rejected by accident
        DecompressStream decoder = make_decoder(kCodecDglz2, limits);
        REQUIRE(decompress_all(stream_bytes, decoder) == data);
    }
    {
        StreamLimits limits;
        limits.expected_total_out = data.size() - 1;
        DecompressStream decoder = make_decoder(kCodecDglz2, limits);
        REQUIRE_EQ(attempt_decode(stream_bytes, decoder).status, Status::kInvalid);
    }
}

TEST(decompress_move_assignment) {
    const std::vector<std::byte> data = mixed_bytes(1000, 1000);
    const std::vector<std::byte> stream_bytes = encode_stream(data, kCodecDglz2, 512);
    DecompressStream source = make_decoder(kCodecDglz2);
    std::size_t consumed = 0;
    REQUIRE_EQ(source.push(stream_bytes, consumed), Status::kOk);
    REQUIRE(source.has_pending());

    DecompressStream target = make_decoder(kCodecDglz);
    target = std::move(source);
    REQUIRE_EQ(target.codec_id(), kCodecDglz2);
    REQUIRE_EQ(target.pending_size(), std::uint32_t{512});
    std::vector<std::byte> out(512);
    std::size_t written = 0;
    REQUIRE_EQ(target.next(out, written), Status::kOk);
    REQUIRE(std::equal(out.begin(), out.end(), data.begin()));

    // The moved-from stream was reset and can be reused.
    REQUIRE(!source.has_pending());
    REQUIRE_EQ(source.pending_size(), std::uint32_t{0});
    std::vector<std::byte> empty;
    written = 5;
    REQUIRE_EQ(source.next(empty, written), Status::kOk);
    REQUIRE_EQ(written, std::size_t{0});
    REQUIRE_EQ(source.status(), Status::kOk);
    std::size_t again = 0;
    REQUIRE_EQ(source.push(stream_bytes, again), Status::kOk);
}

TEST(decompress_accessors) {
    const std::vector<std::byte> data = text_bytes(300);
    const std::vector<std::byte> stream_bytes = encode_stream(data, kCodecDglz2, 128);
    DecompressStream decoder = make_decoder(kCodecDglz2);
    REQUIRE_EQ(decoder.codec_id(), kCodecDglz2);
    REQUIRE_EQ(decoder.total_in(), std::uint64_t{0});
    REQUIRE_EQ(decoder.total_out(), std::uint64_t{0});
    REQUIRE_EQ(decoder.status(), Status::kOk);
    REQUIRE(!decoder.has_pending());

    std::size_t consumed = 0;
    REQUIRE_EQ(decoder.push(stream_bytes, consumed), Status::kOk);
    REQUIRE_EQ(decoder.total_in(), static_cast<std::uint64_t>(consumed));
    std::vector<std::byte> out(decoder.pending_size());
    std::size_t written = 0;
    REQUIRE_EQ(decoder.next(out, written), Status::kOk);
    REQUIRE_EQ(decoder.total_out(), static_cast<std::uint64_t>(written));
}

TEST(decompress_push_block_does_not_mix_with_a_partial_inline_block) {
    const std::vector<std::byte> data = text_bytes(300);
    const std::vector<std::byte> stream_bytes = encode_stream(data, kCodecDglz, 4096);
    DecompressStream decoder = make_decoder(kCodecDglz);
    // A prefix of an inline block is buffered...
    std::size_t consumed = 0;
    REQUIRE_EQ(decoder.push(std::span<const std::byte>(stream_bytes).first(20), consumed), Status::kOk);
    REQUIRE_EQ(consumed, std::size_t{20});
    // ... so a declared block is refused instead of silently dropping it...
    REQUIRE_EQ(decoder.push_block(stream_bytes, static_cast<std::uint32_t>(data.size())), Status::kInvalid);
    REQUIRE_EQ(decoder.status(), Status::kOk);  // non-fatal
    // ... and the inline stream continues from the buffered prefix.
    REQUIRE_EQ(decoder.push(std::span<const std::byte>(stream_bytes).subspan(20), consumed), Status::kOk);
    std::vector<std::byte> out(data.size());
    std::size_t written = 0;
    REQUIRE_EQ(decoder.next(out, written), Status::kOk);
    REQUIRE(out == data);
}

TEST(decompress_reports_consumed_on_failure) {
    // max_total_in = 20 lets the 16-byte header in, then the tables no longer fit:
    // the failure reports the bytes that were already accepted.
    const std::vector<std::byte> data = text_bytes(1000);
    const std::vector<std::byte> stream_bytes = encode_stream(data, kCodecDglz, 1024);
    StreamLimits limits;
    limits.max_total_in = 20;
    DecompressStream decoder = make_decoder(kCodecDglz, limits);
    std::size_t consumed = 0;
    REQUIRE_EQ(decoder.push(stream_bytes, consumed), Status::kInvalid);
    REQUIRE_EQ(consumed, std::size_t{16});
    REQUIRE_EQ(decoder.status(), Status::kInvalid);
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
