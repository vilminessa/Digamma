#include "digamma/util/hex.hpp"

#include <cstdint>

namespace digamma::util {
namespace {

constexpr int hex_digit(char character) noexcept {
    if (character >= '0' && character <= '9') {
        return character - '0';
    }
    if (character >= 'a' && character <= 'f') {
        return character - 'a' + 10;
    }
    if (character >= 'A' && character <= 'F') {
        return character - 'A' + 10;
    }
    return -1;
}

}  // namespace

std::string to_hex(std::span<const std::byte> data) {
    constexpr char kDigits[] = "0123456789abcdef";
    std::string result;
    result.reserve(data.size() * 2);
    for (const std::byte byte : data) {
        const uint8_t value = std::to_integer<uint8_t>(byte);
        result.push_back(kDigits[value >> 4]);
        result.push_back(kDigits[value & 0x0F]);
    }
    return result;
}

std::optional<std::vector<std::byte>> from_hex(std::string_view text) {
    if (text.size() % 2 != 0) {
        return std::nullopt;
    }
    std::vector<std::byte> result;
    result.reserve(text.size() / 2);
    for (std::size_t index = 0; index < text.size(); index += 2) {
        const int high = hex_digit(text[index]);
        const int low = hex_digit(text[index + 1]);
        if (high < 0 || low < 0) {
            return std::nullopt;
        }
        result.push_back(static_cast<std::byte>((high << 4) | low));
    }
    return result;
}

}  // namespace digamma::util
