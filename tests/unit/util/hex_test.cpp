#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "digamma/util/hex.hpp"
#include "test.hpp"

using digamma::util::from_hex;
using digamma::util::to_hex;

namespace {

std::vector<std::byte> bytes(std::initializer_list<uint8_t> values) {
    std::vector<std::byte> result;
    result.reserve(values.size());
    for (const uint8_t value : values) {
        result.push_back(static_cast<std::byte>(value));
    }
    return result;
}

}  // namespace

TEST(hex_to_hex) {
    REQUIRE_EQ(to_hex(bytes({0x00, 0x0F, 0xA5, 0xFF})), std::string("000fa5ff"));
    REQUIRE_EQ(to_hex({}), std::string());
}

TEST(hex_from_hex) {
    const std::vector<std::byte> expected = bytes({0x00, 0x0F, 0xA5, 0xFF});
    const std::optional<std::vector<std::byte>> lower = from_hex("000fa5ff");
    REQUIRE(lower.has_value());
    REQUIRE_EQ(*lower, expected);

    const std::optional<std::vector<std::byte>> upper = from_hex("000FA5FF");
    REQUIRE(upper.has_value());
    REQUIRE_EQ(*upper, expected);

    const std::optional<std::vector<std::byte>> empty = from_hex("");
    REQUIRE(empty.has_value());
    REQUIRE(empty->empty());
}

TEST(hex_round_trip) {
    const std::vector<std::byte> original = bytes({0xDE, 0xAD, 0xBE, 0xEF, 0x01});
    const std::optional<std::vector<std::byte>> parsed = from_hex(to_hex(original));
    REQUIRE(parsed.has_value());
    REQUIRE_EQ(*parsed, original);
}

TEST(hex_from_hex_invalid) {
    REQUIRE(!from_hex("abc").has_value());      // odd length
    REQUIRE(!from_hex("zz").has_value());       // not hex
    REQUIRE(!from_hex("0g").has_value());       // second digit invalid
    REQUIRE(!from_hex("0 1").has_value());      // whitespace is not accepted
}
