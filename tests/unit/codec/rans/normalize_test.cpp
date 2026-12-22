// Frequency normalisation and decoder LUT construction.

#include <array>
#include <cstdint>

#include "digamma/codec/detail/rans/model.hpp"
#include "test_util.hpp"

using digamma::codec::rans::build_cum;
using digamma::codec::rans::build_lut;
using digamma::codec::rans::kScale;
using digamma::codec::rans::kSymbols;
using digamma::codec::rans::normalize;
using digamma::codec::rans::Status;
using digamma::codec::rans::total;

namespace {

using Histogram = std::array<std::uint64_t, kSymbols>;
using Frequencies = std::array<std::uint16_t, kSymbols>;

std::uint64_t sum(const Histogram& histogram) {
    std::uint64_t value = 0;
    for (const std::uint64_t count : histogram) {
        value += count;
    }
    return value;
}

}  // namespace

TEST(rans_normalize_single_symbol) {
    Histogram histogram{};
    histogram[200] = 7;
    Frequencies freq{};
    REQUIRE_EQ(normalize(histogram, sum(histogram), kScale, freq), Status::kOk);
    REQUIRE_EQ(freq[200], std::uint16_t{4096});
    REQUIRE_EQ(total(freq), kScale);
    for (std::size_t symbol = 0; symbol < kSymbols; ++symbol) {
        if (symbol != 200) {
            REQUIRE_EQ(freq[symbol], std::uint16_t{0});
        }
    }
}

TEST(rans_normalize_empty_is_invalid) {
    Histogram histogram{};
    Frequencies freq{};
    REQUIRE_EQ(normalize(histogram, 0, kScale, freq), Status::kInvalid);
}

TEST(rans_normalize_256_symbols) {
    Histogram histogram{};
    histogram.fill(1);
    Frequencies freq{};
    REQUIRE_EQ(normalize(histogram, sum(histogram), kScale, freq), Status::kOk);
    REQUIRE_EQ(total(freq), kScale);
    for (const std::uint16_t value : freq) {
        REQUIRE_EQ(value, std::uint16_t{16});
    }
}

TEST(rans_normalize_reduces_when_over_subscribed) {
    // 100 bins with 1000 samples and 156 bins with 1 sample: the initial
    // sum of max(q, 1) is 4156, so 60 slots have to be taken back.
    Histogram histogram{};
    for (std::size_t symbol = 0; symbol < 100; ++symbol) {
        histogram[symbol] = 1000;
    }
    for (std::size_t symbol = 100; symbol < kSymbols; ++symbol) {
        histogram[symbol] = 1;
    }
    Frequencies freq{};
    REQUIRE_EQ(normalize(histogram, sum(histogram), kScale, freq), Status::kOk);
    REQUIRE_EQ(total(freq), kScale);
    REQUIRE_EQ(freq[0], std::uint16_t{39});
    REQUIRE_EQ(freq[59], std::uint16_t{39});
    REQUIRE_EQ(freq[60], std::uint16_t{40});
    REQUIRE_EQ(freq[99], std::uint16_t{40});
    REQUIRE_EQ(freq[100], std::uint16_t{1});
    REQUIRE_EQ(freq[255], std::uint16_t{1});
}

TEST(rans_normalize_adds_when_under_subscribed) {
    // Three symbols: 4096 / 3 = 1365 with remainder 1 each, so one slot goes
    // to the first symbol.
    Histogram histogram{};
    histogram[10] = 1;
    histogram[20] = 1;
    histogram[30] = 1;
    Frequencies freq{};
    REQUIRE_EQ(normalize(histogram, sum(histogram), kScale, freq), Status::kOk);
    REQUIRE_EQ(total(freq), kScale);
    REQUIRE_EQ(freq[10], std::uint16_t{1366});
    REQUIRE_EQ(freq[20], std::uint16_t{1365});
    REQUIRE_EQ(freq[30], std::uint16_t{1365});
}

TEST(rans_normalize_always_sums_to_scale) {
    Histogram histogram{};
    std::uint64_t seed = 12345;
    for (std::size_t symbol = 0; symbol < kSymbols; ++symbol) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        histogram[symbol] = seed % 1000;
    }
    Frequencies freq{};
    REQUIRE_EQ(normalize(histogram, sum(histogram), kScale, freq), Status::kOk);
    REQUIRE_EQ(total(freq), kScale);
}

TEST(rans_normalize_rejects_wrong_total) {
    // The histogram sums to 3 but the caller claims 1: scaling by the wrong
    // denominator could overflow the u16 frequencies.
    Histogram histogram{};
    histogram[0] = 2;
    histogram[1] = 1;
    Frequencies freq{};
    REQUIRE_EQ(normalize(histogram, 1, 8, freq), Status::kInvalid);
}

TEST(rans_normalize_rejects_overflowing_product) {
    // histogram[symbol] * scale would wrap the u64 product: reject instead of
    // normalising garbage. Two symbols are needed to skip the trivial
    // single-symbol path.
    Histogram histogram{};
    histogram[0] = (std::uint64_t{1} << 52) + 1;
    histogram[1] = 1;
    Frequencies freq{};
    REQUIRE_EQ(normalize(histogram, sum(histogram), kScale, freq), Status::kInvalid);
}

TEST(rans_normalize_rejects_total_above_int64) {
    // Remainders are int64 internally; a larger total would make the casts UB.
    Histogram histogram{};
    histogram[0] = (std::uint64_t{1} << 63) + 1;  // INT64_MAX + 2
    histogram[1] = 1;
    Frequencies freq{};
    REQUIRE_EQ(normalize(histogram, sum(histogram), kScale, freq), Status::kInvalid);
}

TEST(rans_normalize_non_production_scale) {
    Histogram histogram{};
    histogram[0] = 5;
    histogram[1] = 3;
    Frequencies freq{};
    REQUIRE_EQ(normalize(histogram, 8, 8, freq), Status::kOk);
    REQUIRE_EQ(freq[0], std::uint16_t{5});
    REQUIRE_EQ(freq[1], std::uint16_t{3});
    REQUIRE_EQ(total(freq), std::uint32_t{8});

    // Three equal symbols at scale 8: 2 each, then the two spare slots go to
    // the first two symbols.
    Histogram three{};
    three[0] = 1;
    three[1] = 1;
    three[2] = 1;
    Frequencies small{};
    REQUIRE_EQ(normalize(three, 3, 8, small), Status::kOk);
    REQUIRE_EQ(small[0], std::uint16_t{3});
    REQUIRE_EQ(small[1], std::uint16_t{3});
    REQUIRE_EQ(small[2], std::uint16_t{2});
    REQUIRE_EQ(total(small), std::uint32_t{8});
}

TEST(rans_build_lut_rejects_wrong_cum) {
    auto table = rans_test::table_of({{'a', 5}, {'b', 3}});
    table.cum[static_cast<std::size_t>('b')] = 4;
    digamma::codec::rans::DecodeTable lut;
    REQUIRE_EQ(build_lut(table, 8, lut), Status::kInvalid);
}

TEST(rans_build_cum_and_lut) {
    const auto table = rans_test::table_of({{'a', 5}, {'b', 3}});
    REQUIRE_EQ(table.cum[static_cast<std::size_t>('a')], std::uint16_t{0});
    REQUIRE_EQ(table.cum[static_cast<std::size_t>('b')], std::uint16_t{5});

    digamma::codec::rans::DecodeTable lut;
    REQUIRE_EQ(build_lut(table, 8, lut), Status::kOk);
    REQUIRE_EQ(lut.entries.size(), std::size_t{8});
    constexpr std::uint32_t kSmallScaleBits = 3;
    constexpr std::uint32_t kSmallMask = 7;
    for (std::size_t slot = 0; slot < 5; ++slot) {
        REQUIRE_EQ(digamma::codec::rans::lut_symbol(lut.entries[slot]),
                   static_cast<std::uint8_t>('a'));
        REQUIRE_EQ(digamma::codec::rans::lut_cum(lut.entries[slot], kSmallMask), std::uint32_t{0});
        REQUIRE_EQ(digamma::codec::rans::lut_freq(lut.entries[slot], kSmallScaleBits, kSmallMask),
                   std::uint32_t{5});
    }
    for (std::size_t slot = 5; slot < 8; ++slot) {
        REQUIRE_EQ(digamma::codec::rans::lut_symbol(lut.entries[slot]),
                   static_cast<std::uint8_t>('b'));
        REQUIRE_EQ(digamma::codec::rans::lut_cum(lut.entries[slot], kSmallMask), std::uint32_t{5});
        REQUIRE_EQ(digamma::codec::rans::lut_freq(lut.entries[slot], kSmallScaleBits, kSmallMask),
                   std::uint32_t{3});
    }

    // A table whose frequencies do not cover the scale is rejected.
    auto broken = table;
    broken.freq[static_cast<std::size_t>('a')] = 4;
    build_cum(broken.freq, broken.cum);
    digamma::codec::rans::DecodeTable broken_lut;
    REQUIRE_EQ(build_lut(broken, 8, broken_lut), Status::kInvalid);
}
