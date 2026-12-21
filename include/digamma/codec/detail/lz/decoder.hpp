#pragma once

// LZ reconstruction stage: rebuild a block from six decoded token streams.

#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "digamma/codec/detail/lz/header.hpp"
#include "digamma/codec/detail/lz/streams.hpp"

namespace digamma::codec::lz {

enum class LzError {
    kNone,
    kTruncated,          // a stream ended before the tokens did
    kInvalidValue,       // malformed or non-canonical value coding
    kDistanceOutOfRange, // distance 0 (impossible) or larger than the output so far
    kWindowExceeded,     // distance larger than the allowed window
    kLengthExceeded,     // match or literal run longer than the remaining block
    kSizeMismatch,       // streams do not add up to uncompressed_size
    kTrailingData,       // streams were not fully consumed
};

class LzException : public std::runtime_error {
public:
    LzException(LzError error, std::string message)
        : std::runtime_error(std::move(message)), error_(error) {}

    [[nodiscard]] LzError error() const noexcept { return error_; }

private:
    LzError error_;
};

struct DecodeOptions {
    uint32_t max_window = kMaxWindow;
};

// Rebuilds the block. Throws LzException when the streams violate the format:
// distances are dcode + 1, so a distance is never 0, and 0xFFFFFF as dcode
// means 16 MiB, not a wrapped zero.
[[nodiscard]] std::vector<std::byte> decode_from_streams(const LzStreams& streams, const LzHeader& header,
                                                         const DecodeOptions& options = {});

// Fixed-buffer variant: `out` must have exactly header.uncompressed_size
// bytes. Performs the same format checks but reports the first error as an
// LzError instead of throwing, and never allocates.
[[nodiscard]] LzError decode_from_streams_into(const LzStreams& streams, const LzHeader& header,
                                               const DecodeOptions& options,
                                               std::span<std::byte> out) noexcept;

}  // namespace digamma::codec::lz
