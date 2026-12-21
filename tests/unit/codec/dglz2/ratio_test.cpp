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

std::size_t v1_max_size(const std::vector<std::byte>& data) {
    digamma::codec::dglz::Config config;
    config.max = true;
    const auto result = digamma::codec::dglz::compress(data, config);
    REQUIRE(result.ok());
    return result.bytes.size();
}

double gain(std::size_t baseline, std::size_t candidate) {
    if (baseline == 0) {
        return 0.0;
    }
    return 100.0 * (static_cast<double>(baseline) - static_cast<double>(candidate)) /
           static_cast<double>(baseline);
}

// Best of `rounds` runs, in milliseconds.
template <typename Decode>
double best_ms(Decode&& decode, int rounds) {
    double best = 1e18;
    for (int round = 0; round < rounds; ++round) {
        const auto start = std::chrono::steady_clock::now();
        decode();
        const auto stop = std::chrono::steady_clock::now();
        const double elapsed = std::chrono::duration<double, std::milli>(stop - start).count();
        best = elapsed < best ? elapsed : best;
    }
    return best;
}

std::vector<Corpus> report_corpora() {
    // The small corpora show the fixed overhead; the large ones are the block
    // sizes the container actually uses (>= 256 KiB).
    std::vector<Corpus> report = dglz2_test::corpora();
    report.push_back({"text_256k", dglz2_test::text_bytes(256 * 1024)});
    report.push_back({"json_256k", dglz2_test::repeat_to(dglz2_test::json_bytes(), 256 * 1024)});
    report.push_back({"prose_256k", dglz2_test::prose_bytes(256 * 1024)});
    report.push_back({"prose_1m", dglz2_test::prose_bytes(1u << 20)});
    report.push_back({"prose_4m", dglz2_test::prose_bytes(4u << 20)});
    report.push_back({"json_1m", dglz2_test::repeat_to(dglz2_test::json_bytes(), 1u << 20)});
    report.push_back({"mixed_1m", dglz2_test::repeat_to(dglz2_test::mixed_bytes(), 1u << 20)});
    return report;
}

}  // namespace

TEST(ratio_report) {
    std::cout << "\n[ratio] corpus        v1 max    v2 max   v2 auto  auto gain    v2 cost  cost gain\n";
    for (const Corpus& corpus : report_corpora()) {
        Config forced;
        forced.max = true;
        forced.adaptive = false;
        Config automatic;
        automatic.max = true;  // adaptive is the default
        Config cost = automatic;
        cost.cost_parse = true;
        const std::size_t v1 = v1_max_size(corpus.data);
        const std::size_t v2_forced = compress_ok(corpus.data, forced).size();
        const std::size_t v2_auto = compress_ok(corpus.data, automatic).size();
        const std::size_t v2_cost = compress_ok(corpus.data, cost).size();
        std::cout << "[ratio] " << std::left << std::setw(14) << corpus.name << std::right << std::setw(9)
                  << v1 << std::setw(9) << v2_forced << std::setw(10) << v2_auto << std::setw(9)
                  << fixed(gain(v1, v2_auto), 1) << "%" << std::setw(10) << v2_cost << std::setw(9)
                  << fixed(gain(v2_auto, v2_cost), 1) << "%\n";

        // The codec's own rule: auto is never worse than v1 max by more than 2%.
        REQUIRE(v2_auto * 100 <= v1 * 102);
        // The 1 MiB prose corpus must actually win by at least 5%.
        if (corpus.name == "prose_1m") {
            REQUIRE(v2_auto * 100 <= v1 * 95);
        }
    }
}

TEST(compress_speed_report) {
    std::cout << "\n[speed] compress 1 MiB:          auto      cost   cost/auto\n";
    for (const Corpus& corpus : report_corpora()) {
        if (corpus.name != "prose_1m" && corpus.name != "json_1m" && corpus.name != "mixed_1m") {
            continue;
        }
        Config automatic;
        automatic.max = true;
        Config cost = automatic;
        cost.cost_parse = true;
        const double auto_ms = best_ms([&] { (void)compress_ok(corpus.data, automatic); }, 3);
        const double cost_ms = best_ms([&] { (void)compress_ok(corpus.data, cost); }, 3);
        std::cout << "[speed] " << std::left << std::setw(18) << corpus.name << std::right
                  << std::setw(8) << fixed(auto_ms, 1) << std::setw(10) << fixed(cost_ms, 1)
                  << std::setw(9) << fixed(cost_ms / auto_ms, 2) << "x\n";
    }
}

TEST(decode_speed_report) {
    // 1 MiB of prose: big enough to time, small enough for a debug build.
    // Evaluate the numbers on an optimised build: in Debug the per-token
    // overhead of the test harness dominates.
    const std::vector<std::byte> data = dglz2_test::prose_bytes(1u << 20);
    const std::uint32_t size = static_cast<std::uint32_t>(data.size());

    digamma::codec::dglz::Config v1_config;
    const auto v1 = digamma::codec::dglz::compress(data, v1_config);
    REQUIRE(v1.ok());

    const double v1_ms = best_ms(
        [&] {
            const auto decoded = digamma::codec::dglz::decompress(v1.bytes, size, v1_config);
            REQUIRE(decoded.ok());
        },
        5);

    std::cout << "\n[speed] decode 1 MiB prose: v1 " << fixed(v1_ms, 2) << " ms\n";
    const auto measure = [&](const char* label, const Config& config) {
        const auto params = params_of(config);
        const std::vector<std::byte> payload = compress_ok(data, config);
        const double ms = best_ms(
            [&] {
                const auto decoded = decompress_ok(payload, size, params);
                (void)decoded;
            },
            5);
        std::cout << "[speed]   " << std::left << std::setw(14) << label << std::right << ": " << fixed(ms, 2)
                  << " ms (" << fixed(ms / v1_ms, 2) << "x of v1)\n";
    };

    measure("v2 auto", Config{});
    for (const std::uint8_t ctx : {std::uint8_t{0}, std::uint8_t{3}}) {
        for (const bool rep : {false, true}) {
            Config config;
            config.lit_ctx_bits = ctx;
            config.rep = rep;
            config.adaptive = false;
            const std::string label =
                "v2 ctx=" + std::to_string(ctx) + " rep=" + std::to_string(rep ? 1 : 0);
            measure(label.c_str(), config);
        }
    }
}


