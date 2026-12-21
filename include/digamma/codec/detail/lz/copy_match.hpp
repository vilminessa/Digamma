#pragma once

// Match copy shared by the LZ decoder and the DGLZ2 reconstruction path.
//
// copy_match(dst, distance, length) writes `length` bytes at `dst`, taking
// them from `distance` bytes back. The source may overlap the destination
// (the usual LZ case), so the result is exactly the byte-by-byte semantics
//
//     for (i = 0; i < length; ++i) dst[i] = dst[i - distance];
//
// i.e. the destination region is periodic with period `distance`.
//
// Contract: `distance >= 1` and `distance <= position` (the source lies
// inside the already written prefix); the caller validates this, the copy
// does not. The destination is never written past dst + length, so a match
// that ends at the end of the block cannot overrun it.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace digamma::codec::lz {

inline void copy_match(std::byte* dst, uint32_t distance, uint32_t length) noexcept {
    if (distance == 1) {
        std::memset(dst, std::to_integer<int>(dst[-1]), length);
        return;
    }
    if (distance >= length) {
        std::memcpy(dst, dst - distance, length);
        return;
    }
    std::memcpy(dst, dst - distance, distance);
    uint32_t written = distance;
    while (written < length) {
        // The written prefix is periodic with period `distance`, so copying
        // from its start doubles the valid region each step.
        const uint32_t chunk = written < length - written ? written : length - written;
        std::memcpy(dst + written, dst, chunk);
        written += chunk;
    }
}

}  // namespace digamma::codec::lz
