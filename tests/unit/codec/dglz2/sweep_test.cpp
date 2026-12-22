// Parameter sweep report for DGLZ2: segment_shift x lanes x adaptive x max.
// Every combination is compressed, decoded back and checked against the
// original; one [sweep] line per (corpus, combination) reports the payload
// size and the decode time. The [sweep] prefix is deliberately not [ratio]:
// bench/perf_gate.py parses [ratio] lines and must not see these numbers.
//
// The sweep is slow (dozens of full encode/decode pairs), so it runs only when
// DIGAMMA_SWEEP=1; the normal ctest run returns immediately.
//
// Corpora: a representative subset of the ratio_test report set instead of
// all of it. The full set is ~12 MiB per combination (prose_4m alone is four),
// which at 24 combinations and the max preset takes well over five minutes in
// Release. The subset keeps every shape the sweep is meant to distinguish:
// single_byte (fixed overhead dominates), text_5000 (tiny text),
// json (structured records), random_64k (incompressible),
// mixed_200k (text + noise, several segments), prose_256k (a realistic block
// size where segment_shift and lanes actually matter).

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

#include "dglz2_test_support.hpp"

namespace {

using dglz2_test::CodecParams;
using dglz2_test::compress_ok;
using dglz2_test::Config;
using dglz2_test::Corpus;
using dglz2_test::decompress_ok;
using dglz2_test::params_of;

// DIGAMMA_SWEEP must be exactly "1": any other value (including absent) skips.
bool sweep_enabled() {
#if defined(_MSC_VER)
    char* value = nullptr;
    std::size_t length = 0;
    const bool present = _dupenv_s(&value, &length, "DIGAMMA_SWEEP") == 0 && value != nullptr;
    const bool enabled = present && std::string(value) == "1";
    std::free(value);
    return enabled;
#else
    const char* value = std::getenv("DIGAMMA_SWEEP");
    return value != nullptr && std::string(value) == "1";
#endif
}

std::vector<Corpus> sweep_corpora() {
    std::vector<Corpus> out;
    out.push_back({"single_byte", {std::byte{0x5A}}});
    out.push_back({"text_5000", dglz2_test::text_bytes(5000)});
    out.push_back({"json", dglz2_test::json_bytes()});
    out.push_back({"random_64k", dglz2_test::random_bytes(64 * 1024, 0xC0FFEEu)});
    out.push_back({"mixed_200k", dglz2_test::mixed_bytes()});
    out.push_back({"prose_256k", dglz2_test::prose_bytes(256 * 1024)});
    return out;
}

// Best of `rounds` decodes, in milliseconds. Each round also checks that the
// payload decodes back to the original bytes.
double decode_ms_best(const std::vector<std::byte>& payload, const std::vector<std::byte>& original,
                      const CodecParams& params, int rounds) {
    const auto size = static_cast<std::uint32_t>(original.size());
    double best = 1e18;
    for (int round = 0; round < rounds; ++round) {
        const auto start = std::chrono::steady_clock::now();
        const std::vector<std::byte> decoded = decompress_ok(payload, size, params);
        const auto stop = std::chrono::steady_clock::now();
        REQUIRE(decoded == original);
        const double elapsed = std::chrono::duration<double, std::milli>(stop - start).count();
        best = elapsed < best ? elapsed : best;
    }
    return best;
}

}  // namespace

TEST(parameter_sweep_report) {
    if (!sweep_enabled()) {
        return;
    }

    std::cout << "\n[sweep] DGLZ2 parameter sweep (DIGAMMA_SWEEP=1), best of 5 decodes\n";
    std::cout << "[sweep] " << std::left << std::setw(12) << "corpus" << std::right << std::setw(4) << "ss"
              << std::setw(7) << "lanes" << std::setw(10) << "adaptive" << std::setw(5) << "max"
              << std::setw(10) << "bytes" << std::setw(11) << "decode_ms\n";

    for (const Corpus& corpus : sweep_corpora()) {
        for (const std::uint8_t segment_shift : {std::uint8_t{0}, std::uint8_t{16}}) {
            for (const std::uint32_t lanes : {4u, 8u, 16u}) {
                for (const bool adaptive : {false, true}) {
                    for (const bool use_max : {false, true}) {
                        Config config;
                        config.segment_shift = segment_shift;
                        config.lanes = lanes;
                        config.adaptive = adaptive;
                        config.max = use_max;
                        REQUIRE_EQ(config.validate(), dglz2_test::Status::kOk);

                        const std::vector<std::byte> payload = compress_ok(corpus.data, config);
                        const double decode_ms =
                            decode_ms_best(payload, corpus.data, params_of(config), 5);
                        std::cout << "[sweep] " << std::left << std::setw(12) << corpus.name
                                  << std::right << std::setw(4) << static_cast<int>(segment_shift)
                                  << std::setw(7) << lanes << std::setw(10) << (adaptive ? 1 : 0)
                                  << std::setw(5) << (use_max ? 1 : 0) << std::setw(10)
                                  << payload.size() << std::setw(11) << std::fixed
                                  << std::setprecision(3) << decode_ms << '\n';
                    }
                }
            }
        }
    }
}
