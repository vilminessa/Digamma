// Unit tests for the shared FILETIME <-> Unix time helpers.

#include "digamma/fs/time.hpp"

#include <cstdint>
#include <limits>

#include "test.hpp"

using digamma::fs::filetime_ticks;
using digamma::fs::filetime_ticks_to_unix_ns;
using digamma::fs::kFiletimeEpochTicks;
using digamma::fs::unix_ns_to_filetime_ticks;

namespace {

constexpr std::uint64_t kEpoch = static_cast<std::uint64_t>(kFiletimeEpochTicks);

}  // namespace

TEST(filetime_pack_unpack) {
    REQUIRE_EQ(filetime_ticks(0x89ABCDEFu, 0x01234567u), 0x01234567'89ABCDEFull);
    REQUIRE_EQ(digamma::fs::filetime_ticks_low(0x01234567'89ABCDEFull), 0x89ABCDEFu);
    REQUIRE_EQ(digamma::fs::filetime_ticks_high(0x01234567'89ABCDEFull), 0x01234567u);
}

TEST(filetime_to_unix_ns) {
    REQUIRE_EQ(filetime_ticks_to_unix_ns(kEpoch), std::int64_t{0});
    REQUIRE_EQ(filetime_ticks_to_unix_ns(kEpoch + 10'000'000), std::int64_t{1'000'000'000});
    REQUIRE_EQ(filetime_ticks_to_unix_ns(kEpoch - 10'000'000), std::int64_t{-1'000'000'000});
}

TEST(filetime_to_unix_ns_saturates) {
    // FILETIME can represent times far outside the int64 nanosecond range; the
    // conversion must clamp instead of overflowing (which would be UB).
    REQUIRE_EQ(filetime_ticks_to_unix_ns(std::numeric_limits<std::uint64_t>::max()),
               std::numeric_limits<std::int64_t>::max());
    REQUIRE_EQ(filetime_ticks_to_unix_ns(0), std::numeric_limits<std::int64_t>::min());

    // Exact boundaries: the largest delta that still fits, then one tick more.
    constexpr std::uint64_t kMaxDelta =
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) / 100;
    REQUIRE_EQ(filetime_ticks_to_unix_ns(kEpoch + kMaxDelta),
               static_cast<std::int64_t>(kMaxDelta * 100));
    REQUIRE_EQ(filetime_ticks_to_unix_ns(kEpoch + kMaxDelta + 1),
               std::numeric_limits<std::int64_t>::max());

    constexpr std::uint64_t kMinDelta =
        (static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1) / 100;
    REQUIRE_EQ(filetime_ticks_to_unix_ns(kEpoch - kMinDelta),
               -static_cast<std::int64_t>(kMinDelta * 100));
    REQUIRE_EQ(filetime_ticks_to_unix_ns(kEpoch - kMinDelta - 1),
               std::numeric_limits<std::int64_t>::min());
}

TEST(timespec_to_unix_ns) {
    REQUIRE_EQ(digamma::fs::timespec_to_unix_ns(0, 0), std::int64_t{0});
    REQUIRE_EQ(digamma::fs::timespec_to_unix_ns(1, 500'000'000), std::int64_t{1'500'000'000});
    REQUIRE_EQ(digamma::fs::timespec_to_unix_ns(-1, 500'000'000), std::int64_t{-500'000'000});
    REQUIRE_EQ(digamma::fs::timespec_to_unix_ns(-1, -1), std::int64_t{-1'000'000'001});

    // Saturation instead of signed overflow.
    REQUIRE_EQ(digamma::fs::timespec_to_unix_ns(std::numeric_limits<std::int64_t>::max(), 0),
               std::numeric_limits<std::int64_t>::max());
    REQUIRE_EQ(digamma::fs::timespec_to_unix_ns(std::numeric_limits<std::int64_t>::min(), 0),
               std::numeric_limits<std::int64_t>::min());
    constexpr std::int64_t kMaxSeconds = std::numeric_limits<std::int64_t>::max() / 1'000'000'000;
    REQUIRE_EQ(digamma::fs::timespec_to_unix_ns(kMaxSeconds, 854'775'807),
               std::numeric_limits<std::int64_t>::max());
    REQUIRE_EQ(digamma::fs::timespec_to_unix_ns(kMaxSeconds, 854'775'808),
               std::numeric_limits<std::int64_t>::max());
    constexpr std::int64_t kMinSeconds = std::numeric_limits<std::int64_t>::min() / 1'000'000'000;
    REQUIRE_EQ(digamma::fs::timespec_to_unix_ns(kMinSeconds, -854'775'808),
               std::numeric_limits<std::int64_t>::min());
    REQUIRE_EQ(digamma::fs::timespec_to_unix_ns(kMinSeconds, -854'775'809),
               std::numeric_limits<std::int64_t>::min());
}

TEST(unix_ns_to_timespec_floors) {
    std::int64_t seconds = 0;
    std::int64_t nanoseconds = 0;
    digamma::fs::unix_ns_to_timespec(-1, seconds, nanoseconds);
    REQUIRE_EQ(seconds, std::int64_t{-1});
    REQUIRE_EQ(nanoseconds, std::int64_t{999'999'999});

    digamma::fs::unix_ns_to_timespec(std::numeric_limits<std::int64_t>::min(), seconds, nanoseconds);
    REQUIRE_EQ(seconds, std::int64_t{-9'223'372'037});
    REQUIRE_EQ(nanoseconds, std::int64_t{145'224'192});
    // tv_nsec is always a valid POSIX field.
    REQUIRE(nanoseconds >= 0);
    REQUIRE(nanoseconds < 1'000'000'000);

    constexpr std::int64_t kSamples[] = {0, 1, -1, 999'999'999, -999'999'999,
                                        1'767'323'045'000'000'000LL};
    for (const std::int64_t ns : kSamples) {
        digamma::fs::unix_ns_to_timespec(ns, seconds, nanoseconds);
        REQUIRE_EQ(digamma::fs::timespec_to_unix_ns(seconds, nanoseconds), ns);
    }
}

TEST(unix_ns_to_filetime_ticks) {
    REQUIRE_EQ(unix_ns_to_filetime_ticks(0), kEpoch);
    REQUIRE_EQ(unix_ns_to_filetime_ticks(1'000'000'000), kEpoch + 10'000'000);
    REQUIRE_EQ(unix_ns_to_filetime_ticks(-1'000'000'000), kEpoch - 10'000'000);
    REQUIRE_EQ(unix_ns_to_filetime_ticks(std::numeric_limits<std::int64_t>::min()) > 0, true);
}

TEST(unix_ns_to_filetime_ticks_floors) {
    // -1 ns is -0.01 ticks: floor gives the previous tick, truncation the epoch.
    REQUIRE_EQ(unix_ns_to_filetime_ticks(-1), kEpoch - 1);
    REQUIRE_EQ(unix_ns_to_filetime_ticks(-100), kEpoch - 1);
    REQUIRE_EQ(unix_ns_to_filetime_ticks(-101), kEpoch - 2);
}

TEST(filetime_roundtrip) {
    constexpr std::int64_t kSamples[] = {0,        100,      -100,      1'234'567'800,
                                        -987'654'300, 1'767'323'045'000'000'000LL};
    for (const std::int64_t ns : kSamples) {
        REQUIRE_EQ(filetime_ticks_to_unix_ns(unix_ns_to_filetime_ticks(ns)), ns);
    }
}
