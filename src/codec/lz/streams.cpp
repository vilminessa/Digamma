#include "digamma/codec/detail/lz/streams.hpp"

namespace digamma::codec::lz {

uint32_t num_segments(uint32_t uncompressed_size, uint8_t segment_shift) noexcept {
    if (segment_shift == 0 || segment_shift >= 32) {
        // 0 means "one segment for the whole block"; larger shifts are not
        // part of the format and are rejected by encode()/make_header(), the
        // guard here only keeps the helper free of undefined shifts.
        return 1;
    }
    const uint64_t segment_size = 1ull << segment_shift;
    const uint64_t segments = (static_cast<uint64_t>(uncompressed_size) + segment_size - 1) / segment_size;
    return segments == 0 ? 1u : static_cast<uint32_t>(segments);
}

uint32_t segment_of(uint32_t position, uint8_t segment_shift) noexcept {
    if (segment_shift == 0 || segment_shift >= 32) {
        return 0;
    }
    return position >> segment_shift;
}

void LzStreams::resize_segments(uint32_t count) {
    for (auto& sizes : segment_sizes) {
        sizes.assign(count, 0);
    }
}

std::size_t LzStreams::total_size() const noexcept {
    std::size_t total = 0;
    for (const auto& bytes : data) {
        total += bytes.size();
    }
    return total;
}

}  // namespace digamma::codec::lz
