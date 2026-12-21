// Fuzz target: the LZ payload header parser.
//
// Besides "must not crash", this checks a real property: a header the decoder
// accepts must re-encode byte for byte, and the segment helpers must agree
// with the stored num_segments. A violation aborts, which fuzzing reports as a
// finding.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>
#include <vector>

#include "digamma/codec/detail/lz/header.hpp"
#include "digamma/codec/detail/lz/streams.hpp"
#include "fuzz_entry.hpp"

extern "C" int FUZZ_ENTRY(const std::uint8_t* data, std::size_t size) {
    const std::span<const std::byte> bytes(reinterpret_cast<const std::byte*>(data), size);
    const std::optional<digamma::codec::lz::LzHeader> header = digamma::codec::lz::decode_header(bytes);
    if (!header.has_value()) {
        return 0;
    }

    const std::vector<std::byte> reencoded = digamma::codec::lz::encode_header(*header);
    if (reencoded.size() != digamma::codec::lz::kLzHeaderSize ||
        !std::equal(reencoded.begin(), reencoded.end(), bytes.begin())) {
        std::abort();  // accepted header does not round-trip
    }
    if (digamma::codec::lz::num_segments(header->uncompressed_size, header->segment_shift) !=
        header->num_segments) {
        std::abort();  // accepted header disagrees with the segment helper
    }
    if (header->uncompressed_size != 0) {
        (void)digamma::codec::lz::segment_of(header->uncompressed_size - 1, header->segment_shift);
    }
    return 0;
}
