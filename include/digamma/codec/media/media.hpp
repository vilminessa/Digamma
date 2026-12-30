#pragma once

// Media wrapper codec (codec id 0x12, payload versions 1 and 2).
//
// The wrapper frames one or more entries, each carrying a recipe id, a
// recipe-specific header and one or more streams. The payload is
// self-describing and versioned, so a reader rejects an unknown version or
// recipe with kUnsupported instead of guessing.
//
// Recipe 0 is mandatory for every decoder: one stream over the whole entry,
// holding a DGLZ2 payload (docs/DGLZ2.md) or the raw bytes when the stream is
// stored (the STORE fallback). A decoder is not required to support any other
// recipe. This implementation also reads the MEDIA v2 PNG stored-DEFLATE
// recipe with M2PN schema 1 and schema 2 RGB16 layout 1 (docs/MEDIA.md).
//
// The normative payload layout is docs/MEDIA.md.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/dglz2/dglz2.hpp"
#include "digamma/codec/dglz2/params.hpp"
#include "digamma/codec/status.hpp"

namespace digamma::codec::media {

// Codec id as registered in the .v6 codec table (docs/FORMAT.md §11).
inline constexpr std::uint8_t kCodecMedia = 0x12;

// Version of the payload envelope (docs/MEDIA.md §4).
inline constexpr std::uint8_t kPayloadVersion = 1;
inline constexpr std::uint8_t kPayloadVersion2 = 2;

// Recipe 0: one stream per entry over the whole entry, DGLZ2-coded or stored.
inline constexpr std::uint8_t kRecipeDglz2 = 0;

// The TOC parameter block is the 24-byte DGLZ2 parameter block, v2 or v3
// (docs/DGLZ2.md §3): recipe 0 hands it to its inner DGLZ2 stream.
inline constexpr std::size_t kCodecParamsSize = dglz2::kCodecParamsSize;

using Status = codec::Status;
using Result = codec::Result;

// The parameter block of 0x12. It is the inner DGLZ2 parameter block for
// recipe 0 in either payload version; other recipes carry their parameters in
// their own recipe headers.
struct Params {
    dglz2::CodecParams dglz2_params;
};
static_assert(sizeof(Params) == 24, "the TOC parameter block of 0x12 is 24 bytes");

// Encoder settings.
struct Config {
    // Settings of the inner DGLZ2 stream of recipe 0.
    dglz2::Config inner;
    // Resource limit for one block (default: the container's 1 GiB). It bounds
    // the wrapper and is propagated (as min with the inner limit) to the
    // inner DGLZ2 stream of recipe 0.
    std::uint32_t max_block_size = dglz2::kMaxBlockSize;
    // When a recipe stream is not smaller than the raw entry, store it instead
    // (recipe 0 STREAM_STORED). The decoder always accepts stored streams; the
    // flag only changes what the encoder emits.
    bool store_fallback = true;

    // Checks every field this version defines. compress() and decompress()
    // reject an invalid configuration.
    [[nodiscard]] Status validate() const noexcept {
        if (max_block_size == 0) {
            return Status::kInvalid;
        }
        return inner.validate();
    }
};

// The parameter block describing blocks encoded with `config`.
[[nodiscard]] Params params_of(const Config& config) noexcept;

// Serialises the 24-byte parameter block (noexcept: allocation failure is
// reported as kOutOfMemory).
[[nodiscard]] Status encode_params(const Params& params, std::vector<std::byte>& out) noexcept;

// Parses and validates a parameter block; the rules are DGLZ2's
// (docs/DGLZ2.md §3): unknown version -> kUnsupported, wrong length ->
// kTruncated/kInvalid.
[[nodiscard]] Status decode_params(std::span<const std::byte> data, Params& out) noexcept;

// Compresses one block using the legacy recipe-0 payload version 1.
// Deterministic for the same input and configuration.
// Empty input is stored as an empty entry. No exception crosses the boundary:
// allocation failures are reported as kOutOfMemory.
[[nodiscard]] Result compress(std::span<const std::byte> data, const Config& config = {}) noexcept;

// Encodes one recipe-0 entry using payload version 2. Unlike compress(), this
// helper is for the registered container codec; compress() remains the stable
// legacy v1 API.
[[nodiscard]] Result compress_v2_recipe0(std::span<const std::byte> data,
                                         const Config& config = {}) noexcept;

// Decodes a media payload that must expand to exactly expected_size bytes.
// Every stream is consumed exactly: trailing bytes are kCorrupt. `params` is
// the TOC codec table entry of id 0x12. No exception crosses the boundary:
// allocation failures are reported as kOutOfMemory.
[[nodiscard]] Result decompress(std::span<const std::byte> payload, std::uint32_t expected_size,
                                const Params& params,
                                std::uint32_t max_block_size = dglz2::kMaxBlockSize) noexcept;

}  // namespace digamma::codec::media
