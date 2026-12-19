// Prints the compression ratio of every corpus. The numbers are informational
// (a report in the test output, not an assertion); the only hard requirement is
// that each payload round-trips.

#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "dglz_test_support.hpp"

namespace {

using dglz_test::compress_ok;
using dglz_test::Config;
using dglz_test::Corpus;
using dglz_test::decompress_ok;

std::string fixed(double value, int precision) {
    std::ostringstream stream;
    stream << std::fixed << std::setprecision(precision) << value;
    return stream.str();
}

std::string general(double value, int precision) {
    std::ostringstream stream;
    stream << std::setprecision(precision) << value;
    return stream.str();
}

void report(const Corpus& corpus, bool use_max) {
    Config config;
    config.max = use_max;
    const std::vector<std::byte> payload = compress_ok(corpus.data, config);
    const std::vector<std::byte> decoded =
        decompress_ok(payload, static_cast<std::uint32_t>(corpus.data.size()), config);
    REQUIRE(decoded == corpus.data);

    const double input = static_cast<double>(corpus.data.size());
    const double output = static_cast<double>(payload.size());
    std::cout << "[ratio] " << std::left << std::setw(14) << corpus.name << std::right << std::setw(5)
              << (use_max ? "max" : "fast") << std::setw(10) << corpus.data.size() << std::setw(10)
              << payload.size() << std::setw(10) << general(input / output, 4) << std::setw(9)
              << fixed(100.0 * output / input, 1) << "%\n";
}

}  // namespace

TEST(ratio_report) {
    std::cout << "\n[ratio] corpus        mode    input     output     ratio     size\n";
    for (const Corpus& corpus : dglz_test::corpora()) {
        for (const bool use_max : {false, true}) {
            report(corpus, use_max);
        }
    }
}
