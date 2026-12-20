#pragma once

// DGLZ2 block codec (codec id 0x11, params version 2).
//
// compress() parses the block with the DGLZ2 match finder/parser, splits the
// tokens over eight streams, normalises one rANS model per stream (one per LIT
// context when literal contexts are on) and codes every (stream, segment)
// slice with the rANS layer. decompress() reverses the path; every size field
// is validated against the remaining payload before it is used.
//
// The payload layout is normative in docs/DGLZ2.md. The codec registry maps
// id 0x11 to this module; STORE (0x00) and DGLZ v1 (0x10) are handled by their
// own modules.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/dglz2/common.hpp"
#include "digamma/codec/dglz2/params.hpp"
#include "digamma/codec/lz/common.hpp"
#include "digamma/codec/rans/common.hpp"

namespace digamma::codec::dglz2 {

// Encoder settings. `max` selects the "max" preset (lazy2 parsing, all four
// repeat candidates, longer chains); otherwise "fast". `rep` enables repeat
// distances and `lit_ctx_bits` enables context-modelled literals (0 = off).
// `segment_shift` is the segment size (16 => 64 KiB, 0 => one segment).
struct Config {
    bool max = false;
    std::uint32_t lanes = rans::kDefaultLanes;
    std::uint8_t segment_shift = 16;
    std::uint32_t max_window = lz::kMaxWindow;
    std::uint32_t max_block_size = kMaxBlockSize;
    bool rep = true;
    std::uint8_t lit_ctx_bits = 3;
};

struct Result {
    Status status = Status::kOk;
    std::vector<std::byte> bytes;

    [[nodiscard]] bool ok() const noexcept {
        return status == Status::kOk;
    }
};

// The parameter block describing a block encoded with `config`.
[[nodiscard]] CodecParams params_of(const Config& config);

// Compresses a non-empty block. An empty input is rejected (kInvalid): the
// container stores empty blocks with the STORE codec.
[[nodiscard]] Result compress(std::span<const std::byte> data, const Config& config = {});

// Decodes a DGLZ2 payload that must expand to exactly expected_size bytes.
// `params` is the TOC codec table entry of id 0x11 (required by the registry).
[[nodiscard]] Result decompress(std::span<const std::byte> payload, std::uint32_t expected_size,
                                const CodecParams& params,
                                std::uint32_t max_block_size = kMaxBlockSize);

}  // namespace digamma::codec::dglz2
