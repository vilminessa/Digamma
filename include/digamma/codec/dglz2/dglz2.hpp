#pragma once

// DGLZ2 block codec (codec id 0x11, params versions 2 and 3).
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

#include "digamma/codec/dglz2/backend.hpp"
#include "digamma/codec/dglz2/common.hpp"
#include "digamma/codec/dglz2/params.hpp"
#include "digamma/codec/lz/common.hpp"
#include "digamma/codec/rans/common.hpp"

namespace digamma::codec::dglz2 {

// Encoder settings. `max` selects the "max" preset (lazy2 parsing, all four
// repeat candidates, longer chains); otherwise "fast". `rep` enables repeat
// distances and `lit_ctx_bits` enables context-modelled literals (0 = off,
// 1..3 = v2 context bits, 4..8 = order-1 contexts, opt-in and only in a v3
// parameter block).
// `segment_shift` is the segment size (16 => 64 KiB, 0 => one segment). The
// default is 0: every frame repeats its 4 + 8*lanes byte header, so one frame
// per stream is a large ratio win (sweep: never worse, +3-4% on text/json,
// +14-17% on prose, +27-31% on test-data/text.txt); decode parallelism is kept
// across the blocks of a batch. Set 16 to trade ratio for more frames.
//
// With `adaptive` (the default) the encoder may disable REP and LIT contexts
// per block when they are not expected to pay off: a heuristic for blocks
// above kAutoTrialLimit, an exact two-way trial at or below it. The payload
// header records what was actually used, so the decoder needs no extra flag;
// set `adaptive = false` to force the requested features.
struct Config {
    bool max = false;
    std::uint32_t lanes = rans::kDefaultLanes;
    std::uint8_t segment_shift = 0;
    std::uint32_t max_window = lz::kMaxWindow;
    std::uint32_t max_block_size = kMaxBlockSize;
    bool rep = true;
    std::uint8_t lit_ctx_bits = 7;
    bool adaptive = true;
    // Parser selection: kAuto selects the windowed optimal DP for the max and
    // ultra_match presets and the greedy walk for fast; kOptimal forces the
    // windowed optimal DP (`optimal_window` positions of look-ahead); kGreedy
    // forces the greedy walk. Informational in the parameter block:
    // CodecParams::parse_mode stays 0/1 for fast/max.
    ParseMode parse_mode = ParseMode::kAuto;
    std::uint32_t optimal_window = 65536;
    // Encoder-only opt-in: when optimal parse is active, try several
    // optimal_window values and keep the candidate with the smallest real
    // packed payload (stable tie-break: smaller size, then original order).
    // Default off; format/params unchanged.
    bool optimal_window_trial = false;
    // Stronger match-finder preset (opt-in, default off). When enabled the
    // encoder uses a deeper hash chain / nicer match / more lazy steps than
    // the max preset for maximum compression ratio (slower encode). Encoder-
    // only: not recorded in the parameter block and the format stays the same.
    bool ultra_match = false;
    // Allow the sparse frequency-table layout (params v3). The block decides
    // by the canonical rule once its models are built, so the payload may stay
    // dense; the parameter block always records the permission.
    //
    // On by default: the ratio gate measured no corpus worse and large wins
    // (text_256k -78.7%, test-data/text.txt -50.6%, prose_1m -27.8%,
    // json_256k -71.9%). Set false to write the v2 dense layout (params v2).
    bool sparse_tables = true;

    // Checks every field this version defines. compress(), decompress() and
    // params_of() reject an invalid configuration.
    [[nodiscard]] Status validate() const noexcept {
        if (lanes == 0 || lanes > rans::kMaxLanes) {
            return Status::kInvalid;
        }
        if (segment_shift != 0 && segment_shift != kSegmentedShift) {
            return Status::kInvalid;
        }
        if (max_window == 0 || max_window > lz::kMaxWindow) {
            return Status::kInvalid;
        }
        if (max_block_size == 0) {
            return Status::kInvalid;
        }
        if (lit_ctx_bits > 8) {
            // Order-1 contexts: up to one table per previous byte. Values 4..8
            // require a v3 parameter block (params_of decides the version).
            return Status::kInvalid;
        }
        if (static_cast<std::uint8_t>(parse_mode) >
            static_cast<std::uint8_t>(ParseMode::kOptimal)) {
            return Status::kInvalid;
        }
        if (optimal_window < 64 || optimal_window > 65536) {
            // parse_optimal() clamps to this range; 0 was silently clamped before,
            // so it is rejected as invalid config now.
            return Status::kInvalid;
        }
        return Status::kOk;
    }
};

// Blocks up to this size are packed twice (all requested features and none)
// and the smaller payload wins; larger blocks use the heuristic only.
inline constexpr std::uint32_t kAutoTrialLimit = 512u * 1024u;

// Order-1 LIT context width used by the ratio report (opt-in). k = 8 measured
// a +4.5% micro gain over k = 3 in the gate (k = 4: +3.9%), but the 0.6 pp
// margin over k = 4 sits inside the MDE (1.62% proxy) and the 1.5% MDE target
// was not strictly met, so this is a recommendation, not a default:
// Config::lit_ctx_bits defaults to 7 (v3, order-1); a v2 reader reports
// decoder (only the dense sparse_tables=false layout is v2 anyway). The gate
// numbers were measured with adaptive = false (or blocks <= 512 KiB) before
// the LIT estimate was fixed.
inline constexpr std::uint8_t kOrder1LitCtxBits = 8;

// Common shape of a codec call that returns a byte buffer
// (digamma/codec/status.hpp).
using Result = codec::Result;

// The parameter block describing a block encoded with `config`.
[[nodiscard]] CodecParams params_of(const Config& config) noexcept;

// Compresses a non-empty block. An empty input is rejected (kInvalid): the
// container stores empty blocks with the STORE codec.
[[nodiscard]] Result compress(std::span<const std::byte> data, const Config& config = {});

// Same, running the entropy stage through `entropy_backend` (nullptr = the CPU
// reference). The payload stays byte-identical when the backend does.
[[nodiscard]] Result compress(std::span<const std::byte> data, const Config& config,
                              Backend* entropy_backend);

// Same, also running the LZ parse through `parse_backend` (nullptr = the CPU
// parser). Either backend may be null independently. A parse backend that
// declines or fails is replaced by the CPU parser; the payload stays
// byte-identical when the backends do.
[[nodiscard]] Result compress(std::span<const std::byte> data, const Config& config,
                              Backend* entropy_backend, ParseBackend* parse_backend);

// Decodes a DGLZ2 payload that must expand to exactly expected_size bytes.
// `params` is the TOC codec table entry of id 0x11 (required by the registry).
[[nodiscard]] Result decompress(std::span<const std::byte> payload, std::uint32_t expected_size,
                                const CodecParams& params,
                                std::uint32_t max_block_size = kMaxBlockSize);

// Convenience overload driven by a Config (validated first). The block limit
// is Config::max_block_size: this overload has no separate max_block_size
// argument (only the CodecParams overload takes one). The 4th argument was
// removed while the project is unreleased, so DIGAMMA_CODEC_API_VERSION stays
// at 1.
[[nodiscard]] Result decompress(std::span<const std::byte> payload, std::uint32_t expected_size,
                                const Config& config);

// Same as the CodecParams overload, with an optional entropy backend
// (nullptr = the CPU reference).
[[nodiscard]] Result decompress(std::span<const std::byte> payload, std::uint32_t expected_size,
                                const CodecParams& params, std::uint32_t max_block_size,
                                Backend* entropy_backend);

// Config-driven variant of the overload above.
[[nodiscard]] Result decompress(std::span<const std::byte> payload, std::uint32_t expected_size,
                                const Config& config, Backend* entropy_backend);

// Noexcept path: decompresses into `out`, whose size is the expected block
// size. No codec exception crosses the boundary (allocation failures become
// kOutOfMemory).
[[nodiscard]] Status decompress_into(std::span<const std::byte> payload, std::span<std::byte> out,
                                     const CodecParams& params,
                                     std::uint32_t max_block_size = kMaxBlockSize) noexcept;

// Same, optionally running the whole block (entropy + reconstruction) through
// `block_backend` (nullptr = the CPU reference). A backend that declines lets
// the CPU path answer.
[[nodiscard]] Status decompress_into(std::span<const std::byte> payload, std::span<std::byte> out,
                                     const CodecParams& params, std::uint32_t max_block_size,
                                     BlockBackend* block_backend) noexcept;

// Noexcept path: compresses into `out`. On success `written` is the payload
// size. When `out` is too small, `written` is the required size and the status
// is kInvalid.
[[nodiscard]] Status compress_into(std::span<const std::byte> data, std::span<std::byte> out,
                                   std::size_t& written, const Config& config = {}) noexcept;

}  // namespace digamma::codec::dglz2
