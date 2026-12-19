#include "digamma/codec/lz/match_finder.hpp"

#include <algorithm>
#include <stdexcept>

namespace digamma::codec::lz {

MatchFinder::MatchFinder(std::span<const std::byte> data, MatchFinderParams params, uint32_t max_window)
    : data_(data), params_(params), max_window_(max_window) {
    if (params_.hash_bits == 0 || params_.hash_bits > 31) {
        throw std::invalid_argument("MatchFinder: hash_bits must be in [1, 31]");
    }
    if (data_.size() > 0xFFFFFFFFull) {
        throw std::invalid_argument("MatchFinder: input does not fit 32-bit positions");
    }
    head_.assign(std::size_t{1} << params_.hash_bits, kNil);
    prev_.assign(data_.size(), kNil);
}

uint32_t MatchFinder::hash4(uint32_t position) const noexcept {
    const uint32_t value = load_u32_le(data_.data() + position);
    return (value * kHashMul) >> (32 - params_.hash_bits);
}

void MatchFinder::insert_upto(uint32_t position) {
    const uint32_t n = static_cast<uint32_t>(data_.size());
    if (position > n) {
        position = n;
    }
    while (inserted_ < position) {
        const uint32_t current = inserted_++;
        if (static_cast<std::size_t>(current) + 4 > data_.size()) {
            continue;  // no full 4-byte hash near the end of the input
        }
        const uint32_t hash = hash4(current);
        prev_[current] = head_[hash];
        head_[hash] = current;
    }
}

uint32_t MatchFinder::match_length(uint32_t candidate, uint32_t position, uint32_t max_length) const noexcept {
    uint32_t length = 0;
    while (length < max_length && data_[candidate + length] == data_[position + length]) {
        ++length;
    }
    return length;
}

std::optional<Match> MatchFinder::find_best(uint32_t position) const {
    if (static_cast<std::size_t>(position) + 4 > data_.size()) {
        return std::nullopt;
    }
    const uint32_t max_length =
        static_cast<uint32_t>(std::min<std::size_t>(data_.size() - position, kMaxMatchEnc));
    uint32_t best_length = kMinMatchEnc - 1;
    uint32_t best_distance = 0;
    uint32_t depth = 0;
    uint32_t candidate = head_[hash4(position)];
    while (candidate != kNil && depth < params_.max_chain) {
        const uint32_t distance = position - candidate;
        if (distance > max_window_) {
            break;  // the chain only gets older, so every later distance is larger too
        }
        ++depth;
        const uint32_t length = match_length(candidate, position, max_length);
        if (length > best_length) {
            best_length = length;
            best_distance = distance;
            if (length >= params_.nice_len) {
                break;
            }
        }
        candidate = prev_[candidate];
    }
    if (best_distance == 0) {
        return std::nullopt;
    }
    return Match{best_length, best_distance};
}

}  // namespace digamma::codec::lz
