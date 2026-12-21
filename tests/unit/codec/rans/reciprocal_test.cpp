// Exactness of the reciprocal-based division used by the encoder.

#include <array>
#include <cstdint>
#include <random>

#include "digamma/codec/detail/rans/reciprocal.hpp"
#include "test.hpp"

using digamma::codec::rans::divide;
using digamma::codec::rans::make_reciprocal;

// Property: for every production frequency f in [1, 4096] and values up to
// 2^31 - 1 (the encoder invariant x < 2^31), mulhi + one remainder
// correction equals the hardware division exactly.
TEST(rans_reciprocal_matches_division) {
    constexpr std::uint32_t kLimit = std::uint32_t{1} << 31;
    for (std::uint32_t divisor = 1; divisor <= 4096; ++divisor) {
        const auto reciprocal = make_reciprocal(divisor);
        const std::array<std::uint32_t, 12> edges{
            0,
            1,
            2,
            divisor - 1,
            divisor,
            divisor + 1,
            2 * divisor - 1,
            2 * divisor,
            2 * divisor + 1,
            kLimit - 2,
            kLimit - 1,
            0xFFFFFFFFu,
        };
        for (const std::uint32_t value : edges) {
            const auto result = divide(value, reciprocal);
            REQUIRE_EQ(result.quotient, value / divisor);
            REQUIRE_EQ(result.remainder, value % divisor);
        }

        std::mt19937 rng(divisor);
        for (int sample = 0; sample < 64; ++sample) {
            const std::uint32_t value = rng() & (kLimit - 1);
            const auto result = divide(value, reciprocal);
            REQUIRE_EQ(result.quotient, value / divisor);
            REQUIRE_EQ(result.remainder, value % divisor);
        }
    }
}
