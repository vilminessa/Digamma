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
//
// Strategy:
//   - distance 1: memset (one repeated byte);
//   - no overlap (distance >= length): one memcpy;
//   - distance 2..7: the period is expanded into a u64 and stored word by
//     word, advancing by a whole number of periods per store;
//   - distance >= 8: 16-byte (distance >= 16) then 8-byte word copies, which
//     only ever read bytes that were already written - or, for long matches,
//     the doubling memcpy, which the C runtime vectorises;
//   - far sources of long matches are prefetched first;
//   - the tail is always copied byte by byte, so no read or write goes past
//     the match (a wild copy near the end of the block would overrun it).

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__SSE__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 1)
#include <xmmintrin.h>  // _mm_prefetch
#endif
#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>  // _mm_loadu_si128
#endif

namespace digamma::codec::lz {

// Only long matches from a far source are worth an explicit prefetch: short
// matches are dominated by the copy itself.
inline constexpr uint32_t kPrefetchMinLength = 64;
inline constexpr uint32_t kPrefetchMinDistance = 256;

// Overlapping matches at least this long are handed to the C runtime memcpy
// (doubling) instead of the 16-byte wild copy: memcpy is vectorised and wins
// once the copy is long, while the wild copy wins for the many short matches.
inline constexpr uint32_t kLongMatchLength = 128;

namespace copy_detail {

inline uint64_t load_u64(const std::byte* src) noexcept {
    uint64_t value = 0;
    std::memcpy(&value, src, sizeof(value));
    return value;
}

inline void store_u64(std::byte* dst, uint64_t value) noexcept {
    std::memcpy(dst, &value, sizeof(value));
}

// Two independent 8-byte moves instead of an overlapping 16-byte memcpy
// (which would be undefined for distance < 16). SSE2, guaranteed on x64,
// moves the pair in one load and one store.
inline void copy_16(std::byte* dst, const std::byte* src) noexcept {
#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
    const __m128i value = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), value);
#else
    const uint64_t low = load_u64(src);
    const uint64_t high = load_u64(src + 8);
    store_u64(dst, low);
    store_u64(dst + 8, high);
#endif
}

// The `distance`-byte period before dst, repeated to fill a u64. Byte i of the
// pattern is the i-th period byte (normalised to little-endian order), so a
// store of the pattern always starts at phase 0.
inline uint64_t period_pattern(const std::byte* dst, uint32_t distance) noexcept {
    uint64_t pattern = 0;
    if constexpr (std::endian::native == std::endian::little) {
        std::memcpy(&pattern, dst - distance, distance);
    } else {
        for (uint32_t index = 0; index < distance; ++index) {
            pattern |= static_cast<uint64_t>(
                           std::to_integer<uint8_t>(dst[static_cast<std::ptrdiff_t>(index) -
                                                       static_cast<std::ptrdiff_t>(distance)]))
                       << (8 * index);
        }
    }
    // Double the valid bytes until the whole word is periodic.
    uint32_t filled = distance;
    while (filled < 8) {
        pattern |= pattern << (filled * 8);
        filled *= 2;
    }
    return pattern;
}

inline void prefetch_source(const std::byte* src, uint32_t length) noexcept {
    const uint32_t span = length < 256 ? length : 256;
#if defined(__SSE__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 1)
    for (uint32_t offset = 0; offset < span; offset += 64) {
        _mm_prefetch(reinterpret_cast<const char*>(src + offset), _MM_HINT_T0);
    }
#elif defined(__GNUC__) || defined(__clang__)
    for (uint32_t offset = 0; offset < span; offset += 64) {
        __builtin_prefetch(src + offset);
    }
#else
    (void)src;
    (void)span;
#endif
}

}  // namespace copy_detail

inline void copy_match(std::byte* dst, uint32_t distance, uint32_t length) noexcept {
    if (distance >= length) {
        // No overlap (also covers length 0 and the distance 1, length 1
        // case): a plain forward copy is exact.
        std::memcpy(dst, dst - distance, length);
        return;
    }
    if (distance == 1) {
        std::memset(dst, std::to_integer<int>(dst[-1]), length);
        return;
    }
    const std::byte* const src = dst - distance;
    if (length >= kPrefetchMinLength && distance >= kPrefetchMinDistance) {
        copy_detail::prefetch_source(src, length);
    }

    // Overlapping match: the region is periodic with period `distance`.
    if (distance < 8) {
        if (length < 8) {
            while (length-- > 0) {
                *dst = *(dst - distance);
                ++dst;
            }
            return;
        }
        uint64_t pattern = copy_detail::period_pattern(dst, distance);
        // Advance by a whole number of periods per store (the largest that
        // still fits in 8 bytes), so every store starts at phase 0 and the
        // same pattern stays valid; overlapping stores write identical bytes.
        const uint32_t step = (8 / distance) * distance;
        while (length >= 8) {
            copy_detail::store_u64(dst, pattern);
            dst += step;
            length -= step;
        }
        while (length-- > 0) {
            *dst = *(dst - distance);
            ++dst;
        }
        return;
    }

    // distance >= 8 and overlapping: a word read never touches bytes that
    // are not written yet.
    if (length >= kLongMatchLength) {
        // Long overlaps are vectorised by the C runtime: doubling memcpy
        // beats the 16-byte loop once the match is long enough.
        std::memcpy(dst, dst - distance, distance);
        uint32_t written = distance;
        while (written < length) {
            const uint32_t chunk = written < length - written ? written : length - written;
            std::memcpy(dst + written, dst, chunk);
            written += chunk;
        }
        return;
    }
    if (distance >= 16) {
        while (length >= 16) {
            copy_detail::copy_16(dst, dst - distance);
            dst += 16;
            length -= 16;
        }
    }
    while (length >= 8) {
        copy_detail::store_u64(dst, copy_detail::load_u64(dst - distance));
        dst += 8;
        length -= 8;
    }
    while (length-- > 0) {
        *dst = *(dst - distance);
        ++dst;
    }
}

}  // namespace digamma::codec::lz
