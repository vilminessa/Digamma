#pragma once

// Time conversions shared by the directory walk and the core path stat:
// Windows FILETIME <-> Unix time and POSIX timespec <-> Unix time. A FILETIME
// counts 100 ns ticks since 1601-01-01 UTC; the Unix epoch is 1970-01-01.
// Every conversion saturates instead of overflowing, so out-of-range timestamps
// never trigger signed overflow (undefined behaviour) and never wrap around.

#include <cstdint>
#include <limits>

namespace digamma::fs {

// 100 ns ticks between 1601-01-01 and 1970-01-01.
inline constexpr std::int64_t kFiletimeEpochTicks = 116444736000000000LL;

// Nanoseconds in one second: POSIX timespecs and FILETIMEs both need it.
inline constexpr std::int64_t kNanosecondsPerSecond = 1'000'000'000LL;

// Packs a FILETIME low/high pair into 64-bit ticks. Keeping the header free of
// windows.h lets it be included from both fs and core.
[[nodiscard]] inline std::uint64_t filetime_ticks(std::uint32_t low, std::uint32_t high) noexcept {
    return (static_cast<std::uint64_t>(high) << 32) | low;
}

// Splits 64-bit ticks back into a FILETIME pair.
[[nodiscard]] inline std::uint32_t filetime_ticks_low(std::uint64_t ticks) noexcept {
    return static_cast<std::uint32_t>(ticks & 0xFFFFFFFFu);
}

[[nodiscard]] inline std::uint32_t filetime_ticks_high(std::uint64_t ticks) noexcept {
    return static_cast<std::uint32_t>(ticks >> 32);
}

// Ticks -> nanoseconds since the Unix epoch, saturating at the int64 limits.
[[nodiscard]] inline std::int64_t filetime_ticks_to_unix_ns(std::uint64_t ticks) noexcept {
    constexpr std::uint64_t kMax = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    constexpr std::uint64_t kMinMagnitude = kMax + 1;  // |INT64_MIN|
    const auto offset = static_cast<std::uint64_t>(kFiletimeEpochTicks);
    if (ticks >= offset) {
        const std::uint64_t delta = ticks - offset;
        if (delta > kMax / 100) {
            return std::numeric_limits<std::int64_t>::max();
        }
        return static_cast<std::int64_t>(delta * 100);
    }
    const std::uint64_t delta = offset - ticks;
    if (delta > kMinMagnitude / 100) {
        return std::numeric_limits<std::int64_t>::min();
    }
    return -static_cast<std::int64_t>(delta * 100);  // <= |INT64_MIN|, see the check above
}

// Nanoseconds since the Unix epoch -> ticks. Negative times are divided with
// floor semantics (not truncation towards zero), so the conversion is inverse
// to filetime_ticks_to_unix_ns for whole ticks. Values before 1601 clamp to 0.
[[nodiscard]] inline std::uint64_t unix_ns_to_filetime_ticks(std::int64_t ns) noexcept {
    std::int64_t ticks = ns / 100;
    if (ns % 100 != 0 && ns < 0) {
        --ticks;  // floor, not truncation
    }
    const std::int64_t shifted = ticks + kFiletimeEpochTicks;
    if (shifted < 0) {
        return 0;
    }
    return static_cast<std::uint64_t>(shifted);
}

// POSIX timespec (seconds + nanoseconds) -> nanoseconds since the Unix epoch,
// saturating at the int64 limits instead of overflowing (which would be UB).
[[nodiscard]] inline std::int64_t timespec_to_unix_ns(std::int64_t seconds,
                                                     std::int64_t nanoseconds) noexcept {
    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
    constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
    if (seconds > kMax / kNanosecondsPerSecond) {
        return kMax;
    }
    if (seconds < kMin / kNanosecondsPerSecond) {
        return kMin;
    }
    const std::int64_t whole = seconds * kNanosecondsPerSecond;
    if (nanoseconds > 0 && whole > kMax - nanoseconds) {
        return kMax;
    }
    if (nanoseconds < 0 && whole < kMin - nanoseconds) {
        return kMin;
    }
    return whole + nanoseconds;
}

// Nanoseconds since the Unix epoch -> POSIX timespec fields. `nanoseconds` is
// always in [0, 1e9): negative times are split with floor semantics, never
// truncation towards zero (a negative tv_nsec is rejected by utimensat).
inline void unix_ns_to_timespec(std::int64_t ns, std::int64_t& seconds,
                               std::int64_t& nanoseconds) noexcept {
    seconds = ns / kNanosecondsPerSecond;
    nanoseconds = ns % kNanosecondsPerSecond;
    if (nanoseconds < 0) {
        nanoseconds += kNanosecondsPerSecond;
        --seconds;
    }
}

}  // namespace digamma::fs
