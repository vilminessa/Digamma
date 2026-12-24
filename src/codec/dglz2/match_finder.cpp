#include "digamma/codec/detail/dglz2/match_finder.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <stdexcept>

#include "digamma/codec/detail/lz/varint.hpp"
#include "digamma/codec/lz/common.hpp"

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#endif

namespace digamma::codec::dglz2 {
namespace {

// Prefetches the cache line at `address`; a no-op where no builtin exists.
// The address is only ever formed for a live element of data_ or prev_.
inline void prefetch(const void* address) noexcept {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_prefetch(static_cast<const char*>(address), _MM_HINT_T0);
#elif defined(__GNUC__) || defined(__clang__)
    __builtin_prefetch(address);
#else
    (void)address;
#endif
}

}  // namespace

MatchFinder::MatchFinder(std::span<const std::byte> data, MatchFinderParams params,
                         std::uint32_t max_window)
    : data_(data), params_(params), max_window_(max_window) {
    if (data_.size() > 0xFFFFFFFFull) {
        throw std::invalid_argument("MatchFinder: input does not fit 32-bit positions");
    }
    // The head table scales with the block: 16 bits for tiny blocks up to
    // 22 bits (16 MiB of head entries) for blocks of 8 MiB and more.
    hash_bits_ = hash_bits_for_size(data_.size());
    // The chainless 4-byte head is a quarter of the 5-byte one: it holds a
    // single position per bucket, so a smaller table keeps it cache-resident
    // while the 5-byte chain carries the deep search.
    hash4_bits_ = hash_bits_ - 2;
    head_.assign(std::size_t{1} << hash_bits_, lz::kNil);
    head4_.assign(std::size_t{1} << hash4_bits_, lz::kNil);
    prev_.assign(data_.size(), lz::kNil);
}

std::uint32_t MatchFinder::hash5(std::uint32_t position) const noexcept {
    const std::uint32_t low = lz::load_u32_le(data_.data() + position);
    const std::uint32_t high = std::to_integer<std::uint32_t>(data_[position + 4]);
    const std::uint32_t mixed = (low * 0x9E3779B1u) ^ (high * 0x85EBCA77u);
    return mixed >> (32 - hash_bits_);
}

std::uint32_t MatchFinder::hash4(std::uint32_t position) const noexcept {
    // Same multiplicative hash as the v1 match finder.
    const std::uint32_t low = lz::load_u32_le(data_.data() + position);
    return (low * lz::kHashMul) >> (32 - hash4_bits_);
}

std::optional<std::uint32_t> MatchFinder::insert_upto_and_hash(std::uint32_t position) {
    const std::uint32_t n = static_cast<std::uint32_t>(data_.size());
    if (position > n) {
        position = n;
    }
    while (inserted_ < position) {
        const std::uint32_t current = inserted_++;
        if (static_cast<std::size_t>(current) + 4 > data_.size()) {
            continue;  // no full 4-byte hash near the end of the input
        }
        // Both tables are filled from one 32-bit load: the 4-byte head keeps
        // the newest position per bucket (no chain), the 5-byte chain adds the
        // 5th byte and links through prev_. Every inserted position with the
        // same 4 bytes updates the same head4 bucket, so for a true match the
        // h4 head is never older than an h5 candidate. Hash collisions only
        // make a candidate miss the byte-wise match_length check.
        const std::uint32_t low = lz::load_u32_le(data_.data() + current);
        head4_[(low * lz::kHashMul) >> (32 - hash4_bits_)] = current;
        if (static_cast<std::size_t>(current) + 5 > data_.size()) {
            continue;  // no full 5-byte hash near the end of the input
        }
        const std::uint32_t high = std::to_integer<std::uint32_t>(data_[current + 4]);
        const std::uint32_t mixed = (low * 0x9E3779B1u) ^ (high * 0x85EBCA77u);
        const std::uint32_t hash = mixed >> (32 - hash_bits_);
        prev_[current] = head_[hash];
        head_[hash] = current;
    }
    if (static_cast<std::size_t>(position) + 5 > data_.size()) {
        return std::nullopt;  // no full 5-gram at the searched position either
    }
    return hash5(position);
}

void MatchFinder::insert_upto(std::uint32_t position) {
    (void)insert_upto_and_hash(position);
}

std::uint32_t MatchFinder::match_length(std::uint32_t candidate, std::uint32_t position,
                                        std::uint32_t max_len, std::uint32_t best_len) const noexcept {
    if (best_len >= max_len) {
        return 0;  // cannot beat the current best
    }
    // Cheap reject: the match would have to extend past best_len.
    if (data_[candidate + best_len] != data_[position + best_len]) {
        return 0;
    }

    std::uint32_t length = 0;
    // Word-at-a-time comparison; the first differing byte is the lowest set
    // bit of the xor in little-endian byte order (highest in big-endian).
    while (length + 8 <= max_len) {
        std::uint64_t left = 0;
        std::uint64_t right = 0;
        std::memcpy(&left, data_.data() + candidate + length, sizeof(left));
        std::memcpy(&right, data_.data() + position + length, sizeof(right));
        const std::uint64_t difference = left ^ right;
        if (difference != 0) {
            int bit = 0;
            if constexpr (std::endian::native == std::endian::little) {
                bit = std::countr_zero(difference);
            } else {
                bit = std::countl_zero(difference);
            }
            return length + static_cast<std::uint32_t>(static_cast<unsigned>(bit) / 8);
        }
        length += 8;
    }
    while (length < max_len && data_[candidate + length] == data_[position + length]) {
        ++length;
    }
    return length;
}

std::optional<Match> MatchFinder::find_best(std::uint32_t position, std::uint32_t max_len) const {
    if (static_cast<std::size_t>(position) + 5 > data_.size()) {
        return std::nullopt;
    }
    return find_best(position, hash5(position), max_len);
}

std::optional<Match> MatchFinder::find_best(std::uint32_t position, std::uint32_t hash,
                                            std::uint32_t max_len) const {
    if (static_cast<std::size_t>(position) + 5 > data_.size()) {
        return std::nullopt;
    }
    const std::uint32_t max_length =
        static_cast<std::uint32_t>(std::min<std::size_t>(data_.size() - position, max_len));
    std::uint32_t best_length = lz::kMinMatchEnc - 1;
    std::uint32_t best_distance = 0;

    // Probe the chainless 4-byte head first: it holds the newest position of
    // the 4-byte bucket, so a 4-byte match at a new distance (whose 5th byte
    // differs, invisible to the 5-byte chain) is found here. Seeding
    // best_length with its length is safe: every true match in the 5-byte
    // chain has the same 4-byte prefix and was written to the same head4
    // bucket, so it is no newer than the h4 head and an equal length from the
    // chain cannot have a shorter distance. Hash collisions are rejected by
    // match_length's byte comparison.
    const std::uint32_t h4_candidate = head4_[hash4(position)];
    if (h4_candidate != lz::kNil && h4_candidate < position &&
        position - h4_candidate <= max_window_) {
        const std::uint32_t length =
            match_length(h4_candidate, position, max_length, best_length);
        if (length > best_length) {
            best_length = length;
            best_distance = position - h4_candidate;
        }
    }
    // Same early-out as the chain loop: a h4 match that already reaches
    // nice_len or the length cap is kept instead of letting a longer, farther
    // chain match override it.
    if (best_distance != 0 &&
        (best_length >= params_.nice_len || best_length >= max_length)) {
        return Match{best_length, best_distance};
    }

    std::uint32_t depth = 0;
    std::uint32_t candidate = head_[hash];
    while (candidate != lz::kNil && depth < params_.max_chain) {
        const std::uint32_t distance = position - candidate;
        if (distance > max_window_) {
            break;  // the chain only gets older, so every later distance is larger too
        }
        ++depth;
        const std::uint32_t length = match_length(candidate, position, max_length, best_length);
        if (length > best_length) {
            best_length = length;
            best_distance = distance;
            if (length >= params_.nice_len || length >= max_length) {
                break;
            }
        }
        candidate = prev_[candidate];
        if (candidate != lz::kNil) {
            // Start the next chain link and its data early: both are cold.
            prefetch(&prev_[candidate]);
            prefetch(data_.data() + candidate);
        }
    }
    if (best_distance == 0) {
        return std::nullopt;
    }
    return Match{best_length, best_distance};
}

std::size_t MatchFinder::find_pareto(std::uint32_t position, std::uint32_t hash,
                                     std::uint32_t max_len,
                                     std::span<MatchCandidate> out) const {
    if (out.empty() || static_cast<std::size_t>(position) + 5 > data_.size()) {
        return 0;
    }
    const std::uint32_t max_length =
        static_cast<std::uint32_t>(std::min<std::size_t>(data_.size() - position, max_len));
    std::uint32_t best_length = lz::kMinMatchEnc - 1;
    std::uint32_t depth = 0;
    std::size_t count = 0;

    // Same 4-byte head probe as find_best, placed before the chain walk: the
    // shortest candidate is also the newest one (the h4 head), so it goes
    // first in the shortest-first collection below.
    const std::uint32_t h4_candidate = head4_[hash4(position)];
    if (h4_candidate != lz::kNil && h4_candidate < position &&
        position - h4_candidate <= max_window_) {
        const std::uint32_t length =
            match_length(h4_candidate, position, max_length, best_length);
        if (length > best_length) {
            best_length = length;
            out[count++] = MatchCandidate{length, position - h4_candidate};
        }
    }
    if (count != 0 && (best_length >= params_.nice_len || best_length >= max_length)) {
        return count;
    }

    std::uint32_t candidate = head_[hash];
    while (candidate != lz::kNil && depth < params_.max_chain) {
        const std::uint32_t distance = position - candidate;
        if (distance > max_window_) {
            break;
        }
        ++depth;
        const std::uint32_t length = match_length(candidate, position, max_length, best_length);
        if (length > best_length) {
            best_length = length;
            const MatchCandidate entry{length, distance};
            if (count < out.size()) {
                out[count++] = entry;
            } else {
                // The front is longer than the caller's buffer: keep the
                // longest match (the walk finds increasing lengths) and the
                // shortest ones already stored.
                out[out.size() - 1] = entry;
            }
            if (length >= params_.nice_len || length >= max_length) {
                break;
            }
        }
        candidate = prev_[candidate];
        if (candidate != lz::kNil) {
            prefetch(&prev_[candidate]);
            prefetch(data_.data() + candidate);
        }
    }
    // Collected shortest-first; the caller wants decreasing lengths.
    std::reverse(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(count));
    return count;
}

}  // namespace digamma::codec::dglz2
