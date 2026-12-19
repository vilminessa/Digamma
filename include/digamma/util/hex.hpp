#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace digamma::util {

// Lowercase hex, two digits per byte.
[[nodiscard]] std::string to_hex(std::span<const std::byte> data);

// Parses hex text (upper or lower case). Returns nullopt on odd length or a
// non-hex character.
[[nodiscard]] std::optional<std::vector<std::byte>> from_hex(std::string_view text);

}  // namespace digamma::util
