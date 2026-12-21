#include "digamma/codec/detail/dglz2/match_finder.hpp"

#include <algorithm>
#include <stdexcept>

#include "digamma/codec/detail/lz/varint.hpp"
#include "digamma/codec/lz/common.hpp"

namespace digamma::codec::dglz2 {

MatchFinder::MatchFinder(std::span<const std::byte> data, MatchFinderParams params,
                         std::uint32_t max_window)
    : data_(data), params_(params), max_window_(max_window) {
    if (params_.hash_bits == 0 || params_.hash_bits > 31) {
        throw std::invalid_argument("MatchFinder: hash_bits must be in [1, 31]");
    }
    if (data_.size() > 0xFFFFFFFFull) {
        throw std::invalid_argument("MatchFinder: input does not fit 32-bit positions");
    }
    head_.assign(std::size_t{1} << params_.hash_bits, lz::kNil);
    prev_.assign(data_.size(), lz::kNil);
}

std::uint32_t MatchFinder::hash5(std::uint32_t position) const noexcept {
    const std::uint32_t low = lz::load_u32_le(data_.data() + position);
    const std::uint32_t high = std::to_integer<std::uint32_t>(data_[position + 4]);
    const std::uint32_t mixed = (low * 0x9E3779B1u) ^ (high * 0x85EBCA77u);
    return mixed >> (32 - params_.hash_bits);
}

void MatchFinder::insert_upto(std::uint32_t position) {
    const std::uint32_t n = static_cast<std::uint32_t>(data_.size());
    if (position > n) {
        position = n;
    }
    while (inserted_ < position) {
        const std::uint32_t current = inserted_++;
        if (static_cast<std::size_t>(current) + 5 > data_.size()) {
            continue;  // no full 5-byte hash near the end of the input
        }
        const std::uint32_t hash = hash5(current);
        prev_[current] = head_[hash];
        head_[hash] = current;
    }
}

std::uint32_t MatchFinder::match_length(std::uint32_t candidate, std::uint32_t position,
                                        std::uint32_t max_len) const noexcept {
    std::uint32_t length = 0;
    while (length < max_len && data_[candidate + length] == data_[position + length]) {
        ++length;
    }
    return length;
}

std::optional<Match> MatchFinder::find_best(std::uint32_t position, std::uint32_t max_len) const {
    if (static_cast<std::size_t>(position) + 5 > data_.size()) {
        return std::nullopt;
    }
    const std::uint32_t max_length =
        static_cast<std::uint32_t>(std::min<std::size_t>(data_.size() - position, max_len));
    std::uint32_t best_length = lz::kMinMatchEnc - 1;
    std::uint32_t best_distance = 0;
    std::uint32_t depth = 0;
    std::uint32_t candidate = head_[hash5(position)];
    while (candidate != lz::kNil && depth < params_.max_chain) {
        const std::uint32_t distance = position - candidate;
        if (distance > max_window_) {
            break;  // the chain only gets older, so every later distance is larger too
        }
        ++depth;
        const std::uint32_t length = match_length(candidate, position, max_length);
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

}  // namespace digamma::codec::dglz2
