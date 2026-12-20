// Ratio and decode-speed report: DGLZ2 against DGLZ v1 on the same corpora.
// The numbers are informational (printed, not asserted); the only hard checks
// are that every payload round-trips.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "dglz2_test_support.hpp"
#include "digamma/codec/dglz/dglz.hpp"
#include "digamma/codec/dglz/params.hpp"

namespace {

using dglz2_test::compress_ok;
using dglz2_test::Config;
using dglz2_test::Corpus;
using dglz2_test::decompress_ok;
using dglz2_test::params_of;

std::string fixed(double value, int precision) {
    std::ostringstream stream;
    stream << std::fixed << std::setprecision(precision) << value;
    return stream.str();
}

struct Sizes {
    std::size_t fast = 0;
    std::size_t max = 0;
};

Sizes v1_sizes(const std::vector<std::byte>& data) {
    digamma::codec::dglz::Config fast_config;
    digamma::codec::dglz::Config max_config;
    max_config.max = true;
    const auto fast = digamma::codec::dglz::compress(data, fast_config);
    REQUIRE(fast.ok());
    const auto strong = digamma::codec::dglz::compress(data, max_config);
    REQUIRE(strong.ok());
    return {fast.bytes.size(), strong.bytes.size()};
}

Sizes v2_sizes(const std::vector<std::byte>& data) {
    Config fast_config;
    Config max_config;
    max_config.max = true;
    return {compress_ok(data, fast_config).size(), compress_ok(data, max_config).size()};
}

double gain(std::size_t baseline, std::size_t candidate) {
    if (baseline == 0) {
        return 0.0;
    }
    return 100.0 * (static_cast<double>(baseline) - static_cast<double>(candidate)) /
           static_cast<double>(baseline);
}

// Best of `rounds` decode runs, in milliseconds.
template <typename Decode>
double best_ms(Decode&& decode, int rounds) {
    double best = 1e18;
    for (int round = 0; round < rounds; ++round) {
        const auto start = std::chrono::steady_clock::now();
        decode();
        const auto stop = std::chrono::steady_clock::now();
        const double elapsed =
            std::chrono::duration<double, std::milli>(stop - start).count();
        best = elapsed < best ? elapsed : best;
    }
    return best;
}

}  // namespace

TEST(ratio_report) {
    // The small corpora show the fixed overhead; the large ones are the block
    // sizes the container actually uses (>= 256 KiB).
    std::vector<Corpus> report = dglz2_test::corpora();
    report.push_back({"text_256k", dglz2_test::text_bytes(256 * 1024)});
    report.push_back({"json_256k", dglz2_test::repeat_to(dglz2_test::json_bytes(), 256 * 1024)});
    report.push_back({"prose_256k", dglz2_test::prose_bytes(256 * 1024)});
    report.push_back({"prose_1m", dglz2_test::prose_bytes(1u << 20)});
    report.push_back({"json_1m", dglz2_test::repeat_to(dglz2_test::json_bytes(), 1u << 20)});
    report.push_back({"mixed_1m", dglz2_test::repeat_to(dglz2_test::mixed_bytes(), 1u << 20)});

    std::cout << "\n[ratio] corpus        v1 fast    v1 max    v2 fast    v2 max   max gain\n";
    for (const Corpus& corpus : report) {
        const Sizes v1 = v1_sizes(corpus.data);
        const Sizes v2 = v2_sizes(corpus.data);
        std::cout << "[ratio] " << std::left << std::setw(14) << corpus.name << std::right << std::setw(9)
                  << v1.fast << std::setw(10) << v1.max << std::setw(11) << v2.fast << std::setw(10)
                  << v2.max << std::setw(9) << fixed(gain(v1.max, v2.max), 1) << "%\n";
    }
}

TEST(decode_speed_report) {
    // 1 MiB of text: big enough to time, small enough for a debug build.
    const std::vector<std::byte> data = dglz2_test::text_bytes(1u << 20);
    const std::uint32_t size = static_cast<std::uint32_t>(data.size());

    digamma::codec::dglz::Config v1_config;
    const auto v1 = digamma::codec::dglz::compress(data, v1_config);
    REQUIRE(v1.ok());

    const double v1_ms = best_ms(
        [&] {
            const auto decoded = digamma::codec::dglz::decompress(v1.bytes, size, v1_config);
            REQUIRE(decoded.ok());
        },
        3);

    std::cout << "\n[speed] decode 1 MiB text: v1 " << fixed(v1_ms, 2) << " ms\n";
    for (const std::uint8_t ctx : {std::uint8_t{0}, std::uint8_t{3}}) {
        for (const bool rep : {false, true}) {
            Config v2_config;
            v2_config.lit_ctx_bits = ctx;
            v2_config.rep = rep;
            const auto params = params_of(v2_config);
            const std::vector<std::byte> v2 = compress_ok(data, v2_config);
            const double v2_ms = best_ms(
                [&] {
                    const auto decoded = decompress_ok(v2, size, params);
                    (void)decoded;
                },
                3);
            std::cout << "[speed]   v2 ctx=" << static_cast<int>(ctx) << " rep=" << (rep ? 1 : 0) << ": "
                      << fixed(v2_ms, 2) << " ms (" << fixed(v2_ms / v1_ms, 2) << "x of v1)\n";
            const auto layout = dglz2_test::layout_of(v2);
            const auto totals = dglz2_test::stream_raw_totals(v2, layout);
            std::cout << "[speed]     mask=" << static_cast<int>(layout.stream_mask) << " raw=[";
            for (const auto value : totals) {
                std::cout << value << ' ';
            }
            std::cout << "]\n";
        }
    }
}
