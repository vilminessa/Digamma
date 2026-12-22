#pragma once

// Internal seams of the DGLZ v1 codec, exposed for tests only:
//   - TokenBlock: parsed header plus the entropy-decoded token streams,
//   - decode_token_streams(): payload -> token streams,
//   - reconstruct(): token streams -> block bytes,
//   - compress_with()/decompress_with(): dispatch by codec id inside the codec.
//
// Not part of the public API: consumer code includes
// digamma/codec/dglz/dglz.hpp (or the umbrella digamma/codec/dglz.hpp).

#include <cstddef>
#include <cstdint>
#include <span>

#include "digamma/codec/detail/lz/header.hpp"
#include "digamma/codec/detail/lz/streams.hpp"
#include "digamma/codec/dglz/dglz.hpp"

namespace digamma::codec::dglz {

struct TokenBlock {
    lz::LzHeader header;
    lz::LzStreams streams;
};

[[nodiscard]] Status decode_token_streams(std::span<const std::byte> payload, std::uint32_t expected_size,
                                         std::uint32_t lanes, TokenBlock& out,
                                         std::uint32_t max_block_size = kMaxBlockSize);
[[nodiscard]] Status decode_token_streams(std::span<const std::byte> payload, std::uint32_t expected_size,
                                         const Config& config, TokenBlock& out);

// Rebuilds the block from entropy-decoded token streams. max_window bounds
// match distances exactly like decompress() (the payload does not carry it).
[[nodiscard]] Status reconstruct(const TokenBlock& block, std::vector<std::byte>& out,
                                 std::uint32_t max_window = lz::kMaxWindow);

// Module-level dispatch kept for the seam tests and the codec registry path:
// STORE passes bytes through unchanged; DGLZ calls compress()/decompress().
// Unknown ids return kUnsupported. New code should call the typed entry points
// (compress/decompress/params_of) directly.
[[nodiscard]] Result compress_with(std::uint8_t codec_id, std::span<const std::byte> data,
                                  const Config& config = {});
[[nodiscard]] Result decompress_with(std::uint8_t codec_id, std::span<const std::byte> payload,
                                    std::uint32_t expected_size, const Config& config = {});

}  // namespace digamma::codec::dglz
