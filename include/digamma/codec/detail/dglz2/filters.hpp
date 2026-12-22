#pragma once

// Reversible numeric pre-filters of DGLZ2.
//
// A pre-filter decorrelates fixed-width numeric data (floats, integers, PCM
// samples) before the LZ/rANS stages, so the byte planes of the values become
// long runs instead of noisy interleaved bytes. Every filter is exactly
// reversible for any input size and the inverse restores the original bytes
// bit for bit, so enabling one never costs correctness.
//
// The data is a sequence of little-endian `width`-byte elements. For
// n = in.size(), count = n / width whole elements and tail = n % width:
//
//   shuffle  byte-plane split: out[b * count + e] = in[e * width + b], i.e.
//            plane b gathers byte b of every element. The tail bytes are
//            copied verbatim after the planes. Widths 2/4/8 cover u16/f16,
//            u32/f32 and u64/f64.
//   delta    out[i] = in[i] - in[i - width] modulo 256 for i >= width, and
//            out[i] = in[i] below (the first element is unchanged). The tail
//            follows the same rule: byte i still deltas against byte
//            i - width. Widths 1/2/4/8.
//   xor      out[i] = in[i] ^ in[i - width], same layout rules.
//
// The compositions run the delta (or xor) and then the shuffle in one pass:
// delta_shuffle_forward(x) == shuffle_forward(delta_forward(x)), the usual
// "delta then split" filter for float/int/PCM arrays, without a temporary
// buffer.
//
// Contract: width >= 1 (0 copies the input unchanged), out.size() >=
// in.size(), and `out` does not overlap `in` - the functions read the input
// forward while writing the output, so an aliased span would corrupt the
// source. All functions are noexcept, allocation-free and deterministic.

#include <cstddef>
#include <span>

namespace digamma::codec::dglz2 {

// Byte-plane split of `width`-byte elements.
void shuffle_forward(std::span<const std::byte> in, std::span<std::byte> out, std::size_t width) noexcept;
void shuffle_inverse(std::span<const std::byte> in, std::span<std::byte> out, std::size_t width) noexcept;

// Byte-wise wrapping delta of stride `width`.
void delta_forward(std::span<const std::byte> in, std::span<std::byte> out, std::size_t width) noexcept;
void delta_inverse(std::span<const std::byte> in, std::span<std::byte> out, std::size_t width) noexcept;

// shuffle(delta(x)): delta first, then the byte-plane split.
void delta_shuffle_forward(std::span<const std::byte> in, std::span<std::byte> out, std::size_t width) noexcept;
void delta_shuffle_inverse(std::span<const std::byte> in, std::span<std::byte> out, std::size_t width) noexcept;

// shuffle(xor(x)): xor first, then the byte-plane split.
void xor_shuffle_forward(std::span<const std::byte> in, std::span<std::byte> out, std::size_t width) noexcept;
void xor_shuffle_inverse(std::span<const std::byte> in, std::span<std::byte> out, std::size_t width) noexcept;

}  // namespace digamma::codec::dglz2
