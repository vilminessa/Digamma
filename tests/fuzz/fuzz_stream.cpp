// Fuzz target: the streaming decoder.
//
// Layout: u8 control, then the stream bytes.
//   bit0     codec: 0 = DGLZ v1, 1 = DGLZ2
//   bits1-2  push chunk size: 1, 3, 17 or 4096 bytes
//   bit3     decode into a one-byte-too-small buffer first (retry path)
//
// The stream is pushed in chunks; every block it delivers is compared with the
// block decoder run on the same prefix. Invariants: no crash, the resource
// limits keep memory bounded, and a successful block matches the block codec.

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

// Resource budget for one fuzz input.
constexpr std::uint32_t kMaxBlockSize = 16u << 20;  // 16 MiB
constexpr std::uint64_t kMaxTotal = 64ull << 20;    // 64 MiB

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

}  // namespace

extern "C" int FUZZ_ENTRY(const std::uint8_t* data, std::size_t size) {
    if (size < 2) {
        return 0;
    }
    const std::uint8_t control = data[0];
    const std::span<const std::byte> bytes(reinterpret_cast<const std::byte*>(data) + 1, size - 1);
    const bool dglz2_codec = (control & 1u) != 0;
    constexpr std::size_t kChunks[] = {1, 3, 17, 4096};
    const std::size_t chunk = kChunks[(control >> 1) & 3u];
    const bool short_output = (control & 8u) != 0;

    StreamLimits limits;
    limits.max_block_size = kMaxBlockSize;
    limits.max_block_payload = kMaxTotal;
    limits.max_total_out = kMaxTotal;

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
