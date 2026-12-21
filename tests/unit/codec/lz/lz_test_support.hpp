#pragma once

// Small helpers shared by the LZ unit tests.

#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "digamma/codec/detail/lz/lz.hpp"
#include "digamma/codec/detail/lz/varint.hpp"
#include "test.hpp"

namespace lz_test {

using digamma::codec::lz::LzError;
using digamma::codec::lz::LzException;
using digamma::codec::lz::LzHeader;
using digamma::codec::lz::LzStreams;
using digamma::codec::lz::StreamIndex;

inline std::string to_hex(std::span<const std::byte> bytes) {
    static constexpr char kDigits[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const std::byte byte : bytes) {
        const uint8_t value = std::to_integer<uint8_t>(byte);
        out.push_back(kDigits[value >> 4]);
        out.push_back(kDigits[value & 0x0Fu]);
    }
    return out;
}

inline std::string stream_hex(const LzStreams& streams, StreamIndex index) {
    return to_hex(streams.view(index));
}

inline std::vector<std::byte> bytes_from(std::string_view text) {
    std::vector<std::byte> out;
    out.reserve(text.size());
    for (const char character : text) {
        out.push_back(static_cast<std::byte>(static_cast<uint8_t>(character)));
    }
    return out;
}

inline LzStreams make_streams(const std::vector<uint8_t>& lit, const std::vector<uint8_t>& ll,
                              const std::vector<uint8_t>& ml, const std::vector<uint8_t>& d0,
                              const std::vector<uint8_t>& d1, const std::vector<uint8_t>& d2) {
    LzStreams streams;
    streams.resize_segments(1);
    const std::vector<uint8_t>* const sources[] = {&lit, &ll, &ml, &d0, &d1, &d2};
    for (std::size_t index = 0; index < digamma::codec::lz::kStreamCount; ++index) {
        auto& out = streams.stream(static_cast<StreamIndex>(index));
        for (const uint8_t value : *sources[index]) {
            out.push_back(static_cast<std::byte>(value));
        }
    }
    return streams;
}

inline LzHeader make_header(uint32_t uncompressed_size, uint8_t segment_shift = 16) {
    LzHeader header;
    header.uncompressed_size = uncompressed_size;
    header.segment_shift = segment_shift;
    header.num_segments = digamma::codec::lz::num_segments(uncompressed_size, segment_shift);
    header.stream_mask = digamma::codec::lz::kAllStreamsMask;
    header.window_block = true;
    return header;
}

// Runs fn and returns the LzError it throws, or kNone when it does not throw.
template <typename Function>
LzError expect_error(Function&& function) {
    try {
        function();
    } catch (const LzException& error) {
        return error.error();
    }
    return LzError::kNone;
}

// True when fn throws std::invalid_argument (a configuration error).
template <typename Function>
bool throws_invalid_argument(Function&& function) {
    try {
        function();
    } catch (const std::invalid_argument&) {
        return true;
    }
    return false;
}

}  // namespace lz_test
