// Fuzz target: the streaming API.
//
// Layout: u8 control, u32 limit word (little-endian, optional), then the bytes.
//   bit0     codec: 0 = DGLZ v1, 1 = DGLZ2
//   bits1-2  push chunk size: 1, 3, 17 or 4096 bytes
//   bit3     decode into a one-byte-too-small buffer first (retry path)
//   bit4     tight limits derived from the limit word (otherwise defaults)
//   bits5-7  mode: 0/1 stream decode (codec by bit0), 2 compress round trip,
//            3 STORE block through push_block(), 4 batch of three blocks
//
// Invariants: no crash, the resource limits keep the memory bounded, a
// successfully decoded block equals the block decoder on the same prefix, and
// a compressed stream decompresses back to the input.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>
#include <vector>

#include "digamma/codec/dglz.hpp"
#include "fuzz_entry.hpp"

namespace {

using namespace digamma::codec;

// The stream decoded one block: it must agree with the block decoder.
void cross_check(bool dglz2_codec, std::span<const std::byte> payload, std::span<const std::byte> decoded) {
    std::vector<std::byte> reference;
    if (dglz2_codec) {
        dglz2::Result result =
            dglz2::decompress(payload, static_cast<std::uint32_t>(decoded.size()), dglz2::CodecParams{});
        if (result.status != Status::kOk) {
            std::abort();
        }
        reference = std::move(result.bytes);
    } else {
        dglz::Result result = dglz::decompress(payload, static_cast<std::uint32_t>(decoded.size()));
        if (result.status != Status::kOk) {
            std::abort();
        }
        reference = std::move(result.bytes);
    }
    if (reference.size() != decoded.size() ||
        !std::equal(reference.begin(), reference.end(), decoded.begin())) {
        std::abort();
    }
}

std::uint32_t load_u32(const std::uint8_t* data) noexcept {
    std::uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
        value |= static_cast<std::uint32_t>(data[index]) << (8 * index);
    }
    return value;
}

// Drains the pending blocks of a decoder, comparing every block with the
// matching slice of `source` starting at `source_offset`. Returns false on a
// decoder error.
bool drain_and_compare(DecompressStream& decoder, std::span<const std::byte> source,
                       std::size_t& source_offset, bool short_output) {
    for (;;) {
        const std::uint32_t pending = decoder.pending_size();
        if (pending == 0) {
            return true;
        }
        std::vector<std::byte> out(short_output ? pending - 1 : pending);
        std::size_t written = 0;
        Status status = decoder.next(out, written);
        if (status == Status::kInvalid && written == pending) {
            out.resize(pending);  // the retry path: a bigger buffer
            status = decoder.next(out, written);
        }
        if (status != Status::kOk) {
            return false;
        }
        if (written > source.size() - source_offset) {
            std::abort();
        }
        if (!std::equal(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(written),
                        source.begin() + static_cast<std::ptrdiff_t>(source_offset))) {
            std::abort();
        }
        source_offset += written;
    }
}

}  // namespace

extern "C" int FUZZ_ENTRY(const std::uint8_t* data, std::size_t size) {
    if (size < 5) {
        return 0;
    }
    const std::uint8_t control = data[0];
    const std::uint32_t limit_word = load_u32(data + 1);
    const std::span<const std::byte> bytes(reinterpret_cast<const std::byte*>(data) + 5, size - 5);
    const bool dglz2_codec = (control & 1u) != 0;
    constexpr std::size_t kChunks[] = {1, 3, 17, 4096};
    const std::size_t chunk = kChunks[(control >> 1) & 3u];
    const bool short_output = (control & 8u) != 0;
    const bool tight = (control & 16u) != 0;
    const int mode = (control >> 5) & 7;

    StreamLimits limits;
    limits.max_block_size =
        tight ? 1024u + limit_word % (64u << 10) : static_cast<std::uint32_t>(16u << 20);
    limits.max_block_payload = tight ? 64u + limit_word % (64u << 10) : std::uint64_t{64} << 20;
    limits.max_total_in = tight ? limit_word % (128u << 10) : kNoLimit;
    limits.max_total_out = tight ? limit_word % (128u << 10) : kNoLimit;
    limits.expected_total_out = tight ? limit_word % (128u << 10) : kNoLimit;

    if (mode == 3) {
        // STORE: one declared block, copied into the output.
        DecompressStream store(kCodecStore, {}, limits);
        if (store.push_block(bytes, static_cast<std::uint32_t>(bytes.size())) != Status::kOk) {
            return 0;
        }
        std::vector<std::byte> out(store.pending_size());
        std::size_t written = 0;
        if (store.next(out, written) != Status::kOk) {
            std::abort();
        }
        if (written != bytes.size() || !std::equal(out.begin(), out.end(), bytes.begin())) {
            std::abort();
        }
        (void)store.finish();
        return 0;
    }

    if (mode == 2) {
        // Compression round trip: the blocks must decode back to the input.
        const std::uint32_t block_size =
            std::max<std::uint32_t>(1, std::min<std::uint32_t>(1 + limit_word % 8192, limits.max_block_size));
        std::optional<CompressStream> compressor;
        if (dglz2_codec) {
            compressor.emplace(dglz2::Config{}, block_size, limits);
        } else {
            compressor.emplace(dglz::Config{}, block_size, limits);
        }
        std::vector<std::byte> stream_bytes;
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const std::size_t want = std::min(chunk, bytes.size() - offset);
            std::size_t consumed = 0;
            if (compressor->push(bytes.subspan(offset, want), consumed) != Status::kOk) {
                return 0;
            }
            offset += consumed;
            bool delivered = false;
            StreamBlock block;
            while (compressor->next(block)) {
                stream_bytes.insert(stream_bytes.end(), block.payload.begin(), block.payload.end());
                delivered = true;
            }
            if (consumed == 0 && !delivered) {
                return 0;
            }
        }
        if (compressor->finish() != Status::kOk) {
            return 0;
        }
        StreamBlock block;
        while (compressor->next(block)) {
            stream_bytes.insert(stream_bytes.end(), block.payload.begin(), block.payload.end());
        }
        DecompressStream decoder = dglz2_codec ? DecompressStream(dglz2::CodecParams{})
                                              : DecompressStream(dglz::CodecParams{});
        std::size_t decoded_offset = 0;
        std::size_t source_offset = 0;
        while (decoded_offset < stream_bytes.size()) {
            std::size_t consumed = 0;
            if (decoder.push(std::span<const std::byte>(stream_bytes).subspan(decoded_offset), consumed) !=
                Status::kOk) {
                std::abort();
            }
            decoded_offset += consumed;
            if (!drain_and_compare(decoder, bytes, source_offset, short_output)) {
                std::abort();
            }
            if (consumed == 0 && decoder.pending_size() == 0) {
                break;
            }
        }
        if (decoder.finish() != Status::kOk || source_offset != bytes.size()) {
            std::abort();
        }
        return 0;
    }

    if (mode == 4) {
        // Batch: three arbitrary blocks (DGLZ, DGLZ2, STORE).
        const std::size_t third = bytes.size() / 3;
        const std::span<const std::byte> slices[] = {bytes.first(third), bytes.subspan(third, third),
                                                    bytes.subspan(2 * third)};
        const std::uint8_t codecs[] = {kCodecDglz, kCodecDglz2, kCodecStore};
        std::vector<std::vector<std::byte>> buffers;
        buffers.reserve(3);
        std::vector<std::span<std::byte>> outputs;
        std::vector<BatchBlock> blocks;
        for (int index = 0; index < 3; ++index) {
            std::uint32_t expected = static_cast<std::uint32_t>(slices[index].size());
            if (codecs[index] != kCodecStore && slices[index].size() >= 8) {
                // A stream payload starts with its header: use its size field
                // when it is plausible so valid blocks actually decode.
                const std::uint32_t declared =
                    load_u32(reinterpret_cast<const std::uint8_t*>(slices[index].data()) + 4);
                if (declared != 0 && declared <= limits.max_block_size && declared <= (1u << 20)) {
                    expected = declared;
                }
            }
            buffers.emplace_back(expected);
            outputs.push_back(buffers.back());
            blocks.push_back(BatchBlock{codecs[index], {}, slices[index], expected});
        }
        BatchDecoder decoder(limits);
        std::vector<BatchItemResult> results(3);
        (void)decoder.decode(blocks, outputs, results);
        for (int index = 0; index < 3; ++index) {
            if (results[index].status != Status::kOk) {
                continue;
            }
            if (results[index].written != blocks[index].expected_size) {
                std::abort();
            }
            const std::span<const std::byte> decoded(buffers[index].data(), results[index].written);
            if (codecs[index] == kCodecStore) {
                if (!std::equal(decoded.begin(), decoded.end(), slices[index].begin())) {
                    std::abort();
                }
            } else {
                cross_check(codecs[index] == kCodecDglz2, slices[index], decoded);
            }
        }
        return 0;
    }

    // Stream decoding.
    std::optional<DecompressStream> decoder;
    if (dglz2_codec) {
        decoder.emplace(dglz2::CodecParams{}, limits);
    } else {
        decoder.emplace(dglz::CodecParams{}, limits);
    }
    std::size_t offset = 0;
    std::size_t block_start = 0;
    while (offset < bytes.size()) {
        const std::size_t want = std::min(chunk, bytes.size() - offset);
        std::size_t consumed = 0;
        if (decoder->push(bytes.subspan(offset, want), consumed) != Status::kOk) {
            break;
        }
        offset += consumed;

        bool delivered = false;
        for (;;) {
            const std::uint32_t pending = decoder->pending_size();
            if (pending == 0) {
                break;
            }
            std::vector<std::byte> out(short_output ? pending - 1 : pending);
            std::size_t written = 0;
            Status status = decoder->next(out, written);
            if (status == Status::kInvalid && written == pending) {
                out.resize(pending);  // the retry path: a bigger buffer
                status = decoder->next(out, written);
            }
            if (status != Status::kOk) {
                break;
            }
            cross_check(dglz2_codec, bytes.subspan(block_start, offset - block_start),
                        std::span<const std::byte>(out).first(written));
            block_start = offset;
            delivered = true;
        }

        if (consumed == 0 && !delivered) {
            break;  // no progress: do not spin
        }
    }
    (void)decoder->finish();
    return 0;
}
