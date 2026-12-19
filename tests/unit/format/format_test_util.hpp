#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "digamma/util/hex.hpp"
#include "test.hpp"

namespace format_test {

// from_hex() is strict: strip spaces/newlines first so vectors can be written
// in the readable "D7 44 47 ..." form.
inline std::string strip_hex_whitespace(std::string_view text) {
    std::string cleaned;
    cleaned.reserve(text.size());
    for (const char character : text) {
        if (character == ' ' || character == '\n' || character == '\r' || character == '\t') {
            continue;
        }
        cleaned.push_back(character);
    }
    return cleaned;
}

inline std::vector<std::byte> hex_bytes(std::string_view text) {
    const std::optional<std::vector<std::byte>> value = digamma::util::from_hex(strip_hex_whitespace(text));
    REQUIRE(value.has_value());
    return *value;
}

inline std::string hex_text(std::span<const std::byte> data) {
    return digamma::util::to_hex(data);
}

inline std::string text_of(std::span<const std::byte> data) {
    return std::string(reinterpret_cast<const char*>(data.data()), data.size());
}

inline std::vector<std::byte> text_bytes(std::string_view text) {
    std::vector<std::byte> out;
    out.reserve(text.size());
    for (const char character : text) {
        out.push_back(static_cast<std::byte>(static_cast<unsigned char>(character)));
    }
    return out;
}

inline void flip_byte(std::vector<std::byte>& data, std::size_t index) {
    REQUIRE(index < data.size());
    data[index] = static_cast<std::byte>(std::to_integer<uint8_t>(data[index]) ^ 0xFFu);
}

}  // namespace format_test
