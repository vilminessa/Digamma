#pragma once

// DGLZ block codec: the six LZ token streams entropy coded with rANS.
//
// compress() runs the LZ parser of the LZ layer, normalises one rANS model per
// token stream and codes every (stream, segment) slice with the rANS layer.
// decompress() reverses the path; every size field is validated against the
// remaining payload before it is used, expected_size is bounded by
// Config::max_block_size, and the total raw size of all token streams is
// bounded as well (see docs/DGLZ.md §9), so a corrupt block never drives an
// allocation larger than a small multiple of the block size. The payload
// layout is normative in docs/DGLZ.md.
//
// The codec registry is deliberately minimal: id 0 is STORE (identity), id
// 0x10 is DGLZ. Anything else is kUnsupported.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/dglz/common.hpp"
#include "digamma/codec/dglz/params.hpp"
#include "digamma/codec/rans/common.hpp"

namespace digamma::codec::dglz {

class RansBackend;  // defined in backend.hpp

// Encoder and decoder settings.
//
// `max` selects the LZ "max" preset (otherwise "fast"); `lanes` is the rANS
// interleaving factor; `segment_shift` is the LZ segment size (16 => 64 KiB,
// 0 => one segment for the whole block); `max_window` bounds match distances;
// `max_block_size` is the resource limit for one block (default 1 GiB, the
// container limit; tighten it, or raise it up to the u32 limit, as needed).
// The decoder reads segment_shift and the window from the payload, so only
// `lanes`, `max_window`, `max_block_size` and the backend fields matter there.
//
// `rans_backend` (not owned) lets the decoder hand the rANS stage to another
// implementation. It is only tried for payloads of at least
// `min_accel_payload` bytes that expand to at least `min_accel_raw` raw bytes;
// when it declines or fails, decoding falls back to the CPU path.
struct Config {
    bool max = false;
    std::uint32_t lanes = rans::kDefaultLanes;
    std::uint8_t segment_shift = kDefaultSegmentShift;
    std::uint32_t max_window = lz::kMaxWindow;
    std::uint32_t max_block_size = kMaxBlockSize;
    RansBackend* rans_backend = nullptr;
    std::uint32_t min_accel_payload = 512u << 10;
    std::uint64_t min_accel_raw = 1u << 20;

    // Checks every field this version defines. compress() and decompress()
    // reject an invalid configuration with kInvalid.
    [[nodiscard]] Status validate() const noexcept {
        if (lanes == 0 || lanes > rans::kMaxLanes) {
            return Status::kInvalid;
        }
        if (segment_shift != 0 && segment_shift != kDefaultSegmentShift) {
            return Status::kInvalid;
        }
        if (max_window == 0 || max_window > lz::kMaxWindow) {
            return Status::kInvalid;
        }
        if (max_block_size == 0) {
            return Status::kInvalid;
        }
        return Status::kOk;
    }
};

// Common shape of a codec call that returns a byte buffer
// (digamma/codec/status.hpp).
using Result = codec::Result;

// The parameter block describing a block encoded with `config`. An invalid
// configuration maps to a parameter block that decode_params() rejects
// (lanes 0), never to a silently narrowed one.
[[nodiscard]] CodecParams params_of(const Config& config) noexcept;

// Compresses a non-empty block. An empty input is rejected (kInvalid): the
// container stores empty blocks with the STORE codec.
[[nodiscard]] Result compress(std::span<const std::byte> data, const Config& config = {});

// Decodes a DGLZ payload that must expand to exactly expected_size bytes.
// expected_size must be in [1, config.max_block_size].
//
// Pass a named third argument: a braced-init `decompress(payload, size, {})`
// is ambiguous between this Config overload and the CodecParams one below.
[[nodiscard]] Result decompress(std::span<const std::byte> payload, std::uint32_t expected_size,
                                const Config& config = {});

// Same, driven by an explicit parameter block (the TOC codec table entry of
// id 0x10). An unknown params version is kUnsupported (the same domain as
// decode_params()), any other invalid field is kInvalid; lanes, segment_shift
// and window come from it, max_block_size bounds the expected size. Mirrors
// the DGLZ2 overload of the same shape.
[[nodiscard]] Result decompress(std::span<const std::byte> payload, std::uint32_t expected_size,
                                const CodecParams& params,
                                std::uint32_t max_block_size = kMaxBlockSize);

// Noexcept path: decompresses into `out`, whose size is the expected block
// size. No codec exception crosses the boundary (allocation failures become
// kOutOfMemory).
[[nodiscard]] Status decompress_into(std::span<const std::byte> payload, std::span<std::byte> out,
                                     const Config& config = {}) noexcept;

// Noexcept path: compresses into `out`. On success `written` is the payload
// size. When `out` is too small, `written` is the required size and the status
// is kInvalid.
[[nodiscard]] Status compress_into(std::span<const std::byte> data, std::span<std::byte> out,
                                   std::size_t& written, const Config& config = {}) noexcept;

}  // namespace digamma::codec::dglz
