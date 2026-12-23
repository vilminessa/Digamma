#pragma once

// Helpers shared by the stream API tests: deterministic corpora, stream
// drivers with a configurable chunking and the per-block cross-checks against
// the block codecs.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "digamma/codec/dglz.hpp"
#include "test.hpp"

namespace stream_test {

using namespace digamma::codec;

inline constexpr std::size_t kAll = static_cast<std::size_t>(-1);

// Both stream codecs, for loops over "the codec".
inline constexpr std::uint8_t kCodecs[] = {kCodecDglz, kCodecDglz2};

inline std::vector<std::byte> bytes_from(std::string_view text) {
    std::vector<std::byte> out;
    out.reserve(text.size());
    for (const char character : text) {
        out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(character)));
    }
    return out;
}

inline std::vector<std::byte> text_bytes(std::size_t count) {
    const std::string unit = "the quick brown fox jumps over the lazy dog. ";
    std::string text;
    text.reserve(count + unit.size());
    while (text.size() < count) {
        text.append(unit);
    }
    text.resize(count);
    return bytes_from(text);
}

inline std::vector<std::byte> pattern_bytes(std::size_t count) {
    const std::string unit = "0123456789abcdef";
    std::vector<std::byte> out;
    out.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(unit[index % unit.size()])));
    }
    return out;
}

inline std::vector<std::byte> random_bytes(std::size_t count, std::uint32_t seed) {
    std::vector<std::byte> out;
    out.reserve(count);
    std::uint32_t state = seed;
    for (std::size_t index = 0; index < count; ++index) {
        state = state * 1664525u + 1013904223u;
        out.push_back(static_cast<std::byte>(state >> 24));
    }
    return out;
}

// Text followed by incompressible noise: both literals and matches.
inline std::vector<std::byte> mixed_bytes(std::size_t text = 30000, std::size_t noise = 30000) {
    std::vector<std::byte> data = text_bytes(text);
    const std::vector<std::byte> tail = random_bytes(noise, 42);
    data.insert(data.end(), tail.begin(), tail.end());
    return data;
}

// Fixed-width records: repeated distances, the shape REP is for.
inline std::vector<std::byte> rep_bytes(std::size_t count) {
    std::string text;
    for (std::uint32_t index = 0; text.size() < count; ++index) {
        text += "record " + std::to_string(index % 10000) + ": alpha beta gamma delta\n";
    }
    text.resize(count);
    return bytes_from(text);
}

// --- codec drivers ----------------------------------------------------------

inline CompressStream make_compressor(std::uint8_t codec_id, std::uint32_t block_size,
                                      StreamLimits limits = {}) {
    if (codec_id == kCodecDglz2) {
        return CompressStream(dglz2::Config{}, block_size, limits);
    }
    return CompressStream(dglz::Config{}, block_size, limits);
}

inline DecompressStream make_decoder(std::uint8_t codec_id, StreamLimits limits = {},
                                     bool lit_ctx = true) {
    if (codec_id == kCodecDglz2) {
        dglz2::CodecParams params;
        params.lit_ctx_bits = lit_ctx ? dglz2::kV2MaxLitCtxBits : std::uint8_t{0};
        if (!lit_ctx) {
            // The flag and the bit count go together: the decoder rejects a
            // payload that uses LIT contexts when the flag says they are off.
            params.flags = static_cast<std::uint8_t>(params.flags & ~dglz2::kFlagLitCtx);
        }
        return DecompressStream(params, limits);
    }
    if (codec_id == kCodecDglz) {
        return DecompressStream(dglz::CodecParams{}, limits);
    }
    return DecompressStream(kCodecStore, {}, limits);
}

// One emitted block, copied out of the stream.
struct CollectedBlock {
    std::vector<std::byte> payload;
    std::uint32_t uncompressed_size = 0;
};

// Runs `data` through the stream in chunks of `chunk` bytes (kAll: one push)
// and returns every emitted block.
inline std::vector<CollectedBlock> compress_blocks(std::span<const std::byte> data, CompressStream& stream,
                                                   std::size_t chunk = kAll) {
    std::vector<CollectedBlock> out;
    const auto drain = [&stream, &out]() -> bool {
        bool delivered = false;
        StreamBlock block;
        while (stream.next(block)) {
            out.push_back({std::vector<std::byte>(block.payload.begin(), block.payload.end()),
                           block.uncompressed_size});
            delivered = true;
        }
        return delivered;
    };
    std::size_t offset = 0;
    while (offset < data.size()) {
        const std::size_t want = chunk == kAll ? data.size() - offset : std::min(chunk, data.size() - offset);
        std::size_t consumed = 0;
        REQUIRE_EQ(stream.push(data.subspan(offset, want), consumed), Status::kOk);
        offset += consumed;
        const bool delivered = drain();
        REQUIRE(consumed != 0 || delivered);  // else this loop would never end
    }
    REQUIRE_EQ(stream.finish(), Status::kOk);
    drain();
    return out;
}

// Concatenated payloads of every block.
inline std::vector<std::byte> compress_all(std::span<const std::byte> data, CompressStream& stream,
                                          std::size_t chunk = kAll) {
    std::vector<std::byte> out;
    for (const CollectedBlock& block : compress_blocks(data, stream, chunk)) {
        out.insert(out.end(), block.payload.begin(), block.payload.end());
    }
    return out;
}

// Decodes a whole stream in chunks of `chunk` bytes (kAll: one push) and
// returns the concatenated output.
inline std::vector<std::byte> decompress_all(std::span<const std::byte> bytes, DecompressStream& stream,
                                            std::size_t chunk = kAll) {
    std::vector<std::byte> out;
    const auto drain = [&stream, &out]() -> bool {
        bool delivered = false;
        for (;;) {
            const std::uint32_t size = stream.pending_size();
            std::vector<std::byte> buffer(size);
            std::size_t written = 0;
            const Status status = stream.next(buffer, written);
            REQUIRE_EQ(status, Status::kOk);
            if (written == 0) {
                return delivered;
            }
            out.insert(out.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(written));
            delivered = true;
        }
    };
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const std::size_t want = chunk == kAll ? bytes.size() - offset : std::min(chunk, bytes.size() - offset);
        std::size_t consumed = 0;
        REQUIRE_EQ(stream.push(bytes.subspan(offset, want), consumed), Status::kOk);
        offset += consumed;
        const bool delivered = drain();
        REQUIRE(consumed != 0 || delivered);  // else this loop would never end
    }
    REQUIRE_EQ(stream.finish(), Status::kOk);
    return out;
}

// Encodes `data` into one stream of `block_size` blocks with a fresh stream.
inline std::vector<std::byte> encode_stream(std::span<const std::byte> data, std::uint8_t codec_id,
                                           std::uint32_t block_size) {
    CompressStream stream = make_compressor(codec_id, block_size);
    return compress_all(data, stream);
}

// Decodes one block payload with the block decoder (the reference decoder).
inline std::vector<std::byte> decode_block(std::uint8_t codec_id, std::span<const std::byte> payload,
                                          std::uint32_t size) {
    if (codec_id == kCodecDglz) {
        dglz::Result result = dglz::decompress(payload, size);
        REQUIRE_EQ(result.status, Status::kOk);
        return std::move(result.bytes);
    }
    dglz2::Result result = dglz2::decompress(payload, size, dglz2::params_of(dglz2::Config{}));
    REQUIRE_EQ(result.status, Status::kOk);
    return std::move(result.bytes);
}

}  // namespace stream_test
