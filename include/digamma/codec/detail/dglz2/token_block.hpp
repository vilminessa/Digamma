#pragma once

// Internal seams of the DGLZ2 codec, exposed for tests only:
//   - TokenBlock: parsed header plus the entropy-decoded token streams,
//   - decode_token_streams(): payload -> token streams,
//   - reconstruct(): token streams -> block bytes.
//
// Not part of the public API: consumer code includes
// digamma/codec/dglz2/dglz2.hpp (or the umbrella digamma/codec/dglz.hpp).

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/detail/dglz2/streams.hpp"
#include "digamma/codec/dglz2/backend.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"

namespace digamma::codec::dglz2 {

struct TokenBlock {
    BlockHeader header;
    TokenStreams streams;
};

[[nodiscard]] Status decode_token_streams(std::span<const std::byte> payload, std::uint32_t expected_size,
                                          const CodecParams& params, TokenBlock& out,
                                          std::uint32_t max_block_size = kMaxBlockSize);

// Same, with an optional entropy backend (nullptr = the CPU reference).
[[nodiscard]] Status decode_token_streams(std::span<const std::byte> payload, std::uint32_t expected_size,
                                          const CodecParams& params, TokenBlock& out,
                                          std::uint32_t max_block_size, Backend* entropy_backend);

// Rebuilds the block from entropy-decoded token streams; `out` is overwritten.
// Every failure of this stage is kCorrupt.
[[nodiscard]] Status reconstruct(const TokenBlock& block, const CodecParams& params,
                                 std::vector<std::byte>& out);

}  // namespace digamma::codec::dglz2
