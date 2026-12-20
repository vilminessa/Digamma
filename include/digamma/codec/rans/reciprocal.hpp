#pragma once

// Exact unsigned division by a constant using a precomputed reciprocal.
//
// magic = floor(2^32 / divisor) + 1 and the quotient estimate
// mulhi(value, magic) is either floor(value / divisor) or one more, so a
// single remainder correction yields the exact quotient. This removes the
// hardware division from the encoder hot loop.

#include <cstdint>

namespace digamma::codec::rans {

struct Reciprocal {
    std::uint32_t divisor = 1;
    std::uint32_t magic = 0;
};

// Precondition: divisor >= 1 (divisor 1 is handled without a magic value).
[[nodiscard]] constexpr Reciprocal make_reciprocal(std::uint32_t divisor) noexcept {
    Reciprocal reciprocal;
    reciprocal.divisor = divisor;
    if (divisor > 1) {
        reciprocal.magic =
            static_cast<std::uint32_t>((std::uint64_t{1} << 32) / divisor + 1);
    }
    return reciprocal;
}

struct Division {
    std::uint32_t quotient = 0;
    std::uint32_t remainder = 0;
};

// Exact for every value < 2^32 and every divisor <= 2^31. The codec only
// uses divisors up to the scale (<= 65535) and values < 2^31.
[[nodiscard]] constexpr Division divide(std::uint32_t value,
                                       const Reciprocal& reciprocal) noexcept {
    if (reciprocal.divisor == 1) {
        return {value, 0};
    }
    std::uint32_t quotient = static_cast<std::uint32_t>(
        (static_cast<std::uint64_t>(value) * reciprocal.magic) >> 32);
    std::uint32_t remainder = value - quotient * reciprocal.divisor;
    if (remainder >= reciprocal.divisor) {
        // The estimate was one too large: the remainder wrapped around.
        --quotient;
        remainder += reciprocal.divisor;
    }
    return {quotient, remainder};
}

}  // namespace digamma::codec::rans
