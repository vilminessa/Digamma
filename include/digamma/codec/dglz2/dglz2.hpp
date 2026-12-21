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
//
// No entry point throws: allocation failures are reported as kOutOfMemory.
// encode_params returns a bare vector and is the only exception (it can throw
// std::bad_alloc).

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/dglz2/common.hpp"
#include "digamma/codec/dglz2/params.hpp"
#include "digamma/codec/dglz2/streams.hpp"
#include "digamma/codec/lz/common.hpp"
#include "digamma/codec/rans/common.hpp"

namespace digamma::codec::dglz2 {

// Encoder settings. `max` selects the "max" preset (lazy2 parsing, all four
// repeat candidates, longer chains); otherwise "fast". `rep` enables repeat
// distances and `lit_ctx_bits` enables context-modelled literals (0 = off).
// `segment_shift` is the segment size (16 => 64 KiB, 0 => one segment).
//
// With `adaptive` (the default) the encoder may disable REP and LIT contexts
// per block when they are not expected to pay off: a heuristic for blocks
// above kAutoTrialLimit, an exact two-way trial at or below it. The payload
// header records what was actually used, so the decoder needs no extra flag;
// set `adaptive = false` to force the requested features.
struct Config {
    bool max = false;
    std::uint32_t lanes = rans::kDefaultLanes;
    std::uint8_t segment_shift = 16;
    std::uint32_t max_window = lz::kMaxWindow;
    std::uint32_t max_block_size = kMaxBlockSize;
    bool rep = true;
    std::uint8_t lit_ctx_bits = 3;
    bool adaptive = true;
};

// Blocks up to this size are packed twice (all requested features and none)
// and the smaller payload wins; larger blocks use the heuristic only.
inline constexpr std::uint32_t kAutoTrialLimit = 512u * 1024u;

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

// The entropy layer alone: parses the payload and rebuilds the eight token
// streams without running the LZ reconstruction. Used by decompress() and by
// the tests that check the LZ/rANS seam.
struct TokenBlock {
    BlockHeader header;
    TokenStreams streams;
};

[[nodiscard]] Status decode_token_streams(std::span<const std::byte> payload, std::uint32_t expected_size,
                                          const CodecParams& params, TokenBlock& out,
                                          std::uint32_t max_block_size = kMaxBlockSize);

// Rebuilds the block from entropy-decoded token streams; decompress() runs it
// after decode_token_streams(). Exposed so tests can feed hand-built streams
// (REP codes, out-of-range distances) that a valid payload would not contain.
// `out` is overwritten. Every failure of this stage is kCorrupt: the entropy
// layer already succeeded, so the streams are inconsistent data, not a
// truncated payload.
[[nodiscard]] Status reconstruct(const TokenBlock& block, const CodecParams& params,
                                 std::vector<std::byte>& out);

}  // namespace digamma::codec::dglz2
