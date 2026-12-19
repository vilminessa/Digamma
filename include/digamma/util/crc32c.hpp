#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace digamma::util {

// CRC-32C (Castagnoli, reflected polynomial 0x82F63B78).
// seed chains calls: crc32c(a + b, 0) == crc32c(b, crc32c(a, 0)).
[[nodiscard]] uint32_t crc32c(std::span<const std::byte> data, uint32_t seed = 0) noexcept;

}  // namespace digamma::util
