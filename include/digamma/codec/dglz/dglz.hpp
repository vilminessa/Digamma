#pragma once

// DGLZ block codec: the six LZ token streams entropy coded with rANS.
//
// compress() runs the LZ parser of the LZ layer, normalises one rANS model per
// token stream and codes every (stream, segment) slice with the rANS layer.
// decompress() reverses the path; every size field is validated against the
// remaining payload before it is used, so a corrupt block never drives an
// allocation. The payload layout is normative in docs/DGLZ.md.
//
// The codec registry is deliberately minimal: id 0 is STORE (identity), id
// 0x10 is DGLZ. Anything else is kUnsupported.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/dglz/common.hpp"
#include "digamma/codec/dglz/params.hpp"
#include "digamma/codec/lz/header.hpp"
#include "digamma/codec/lz/streams.hpp"
#include "digamma/codec/rans/common.hpp"

namespace digamma::codec::dglz {

// Encoder and decoder settings.
//
// `max` selects the LZ "max" preset (otherwise "fast"); `lanes` is the rANS
// interleaving factor; `segment_shift` is the LZ segment size (16 => 64 KiB,
// 0 => one segment for the whole block); `max_window` bounds match distances.
// The decoder reads segment_shift and the window from the payload, so only
// `lanes` and `max_window` matter there.
struct Config {
    bool max = false;
    std::uint32_t lanes = rans::kDefaultLanes;
    std::uint8_t segment_shift = kDefaultSegmentShift;
    std::uint32_t max_window = lz::kMaxWindow;
};

struct Result {
    Status status = Status::kOk;
    std::vector<std::byte> bytes;

    [[nodiscard]] bool ok() const noexcept {
        return status == Status::kOk;
    }
};

// Compresses a non-empty block. An empty input is rejected (kInvalid): the
// container stores empty blocks with the STORE codec.
[[nodiscard]] Result compress(std::span<const std::byte> data, const Config& config = {});

// Decodes a DGLZ payload that must expand to exactly expected_size bytes.
[[nodiscard]] Result decompress(std::span<const std::byte> payload, std::uint32_t expected_size,
                                const Config& config = {});

// The entropy layer alone: parses the payload and rebuilds the six token
// streams without running the LZ reconstruction. Used by decompress() and by
// the tests that check the LZ/rANS seam.
struct TokenBlock {
    lz::LzHeader header;
    lz::LzStreams streams;
};

[[nodiscard]] Status decode_token_streams(std::span<const std::byte> payload, std::uint32_t expected_size,
                                         std::uint32_t lanes, TokenBlock& out);

// Codec registry dispatch. STORE passes bytes through unchanged; DGLZ calls
// compress()/decompress(). Unknown ids return kUnsupported.
[[nodiscard]] Result compress_with(std::uint8_t codec_id, std::span<const std::byte> data,
                                  const Config& config = {});
[[nodiscard]] Result decompress_with(std::uint8_t codec_id, std::span<const std::byte> payload,
                                    std::uint32_t expected_size, const Config& config = {});

}  // namespace digamma::codec::dglz
