// Parameter sweep reports for DGLZ2: first segment_shift x lanes x adaptive x
// max, then the MatchFinderParams presets (max_chain, nice_len, lazy) through
// the internal parse+pack probe. Every combination is compressed and checked;
// one [sweep] line per (corpus, combination) reports the payload size and the
// timing. The [sweep] prefix is deliberately not [ratio]: bench/perf_gate.py
// parses [ratio] lines and must not see these numbers.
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

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

#include "dglz2_test_support.hpp"

// The match-finder sweep needs the codec's anonymous-namespace packing helpers
// (the same probe path ratio_test.cpp uses): include dglz2.cpp a second time
// in this TU with its public entry points renamed, so the production copy in
// the library stays intact and the renamed copy stays local to this test.
#include "digamma/codec/detail/byte_io.hpp"
#include "digamma/codec/detail/dglz2/encode_options.hpp"
#include "digamma/codec/detail/dglz2/match_finder.hpp"
#include "digamma/codec/detail/dglz2/parser.hpp"
#include "digamma/codec/detail/dglz2/streams.hpp"
#include "digamma/codec/detail/dglz2/token_block.hpp"
#include "digamma/codec/detail/lz/varint.hpp"
#include "digamma/codec/detail/rans/model.hpp"
#include "digamma/codec/detail/rans/serialize.hpp"
#include "digamma/codec/rans/codec.hpp"
#include "rans_ctx.hpp"

namespace digamma::codec::dglz2 {
[[nodiscard]] Status sweep_probe_reconstruct(const TokenBlock& block, const CodecParams& params,
                                            std::vector<std::byte>& out);
[[nodiscard]] Result sweep_probe_compress(std::span<const std::byte> data, const Config& config,
                                         Backend* entropy_backend);
[[nodiscard]] Result sweep_probe_compress(std::span<const std::byte> data, const Config& config,
                                         Backend* entropy_backend, ParseBackend* parse_backend);
[[nodiscard]] Result sweep_probe_decompress(std::span<const std::byte> payload,
                                           std::uint32_t expected_size, const CodecParams& params,
                                           std::uint32_t max_block_size,
                                           Backend* entropy_backend);
[[nodiscard]] Result sweep_probe_decompress(std::span<const std::byte> payload,
                                           std::uint32_t expected_size, const Config& config,
                                           Backend* entropy_backend);
[[nodiscard]] Status sweep_probe_decode_token_streams(std::span<const std::byte> payload,
                                                     std::uint32_t expected_size,
                                                     const CodecParams& params, TokenBlock& out,
                                                     std::uint32_t max_block_size,
                                                     Backend* entropy_backend);
[[nodiscard]] Status sweep_probe_decompress_into(std::span<const std::byte> payload,
                                                std::span<std::byte> out,
                                                const CodecParams& params,
                                                std::uint32_t max_block_size,
                                                BlockBackend* block_backend) noexcept;
}  // namespace digamma::codec::dglz2

#define compress sweep_probe_compress
#define compress_into sweep_probe_compress_into
#define decode_token_streams sweep_probe_decode_token_streams
#define decompress sweep_probe_decompress
#define decompress_into sweep_probe_decompress_into
#define decompress_into_limited sweep_probe_decompress_into_limited
#define params_of sweep_probe_params_of
#define reconstruct sweep_probe_reconstruct
#include "dglz2.cpp"
#undef compress
#undef compress_into
#undef decode_token_streams
#undef decompress
#undef decompress_into
#undef decompress_into_limited
#undef params_of
#undef reconstruct

namespace digamma::codec::dglz2 {
namespace {

// Exact payload size for a token sequence, mirroring encode_phases_once in
// ratio_test.cpp (adaptive off, requested features forced).
std::size_t packed_payload_size(std::span<const std::byte> data, const Config& config,
                                 const std::vector<Token>& tokens) {
    BlockHeader base;
    base.version = kFormatVersion;
    base.flags = kHdrFlagWindowBlock;
    base.uncompressed_size = static_cast<std::uint32_t>(data.size());
    base.segment_shift = config.segment_shift;
    base.num_segments = num_segments(static_cast<std::uint32_t>(data.size()), config.segment_shift);

    const BlockStats stats = stats_of(tokens, static_cast<std::uint32_t>(data.size()));
    std::vector<Token> expanded;
    const bool expansion_differs = expand_short_matches(tokens, expanded);
    const bool use_expanded = !config.rep && expansion_differs;
    TokenStreams streams;
    REQUIRE(ok(build_streams(use_expanded ? expanded : tokens, data, config, config.rep, streams,
                              use_expanded ? stats_of(expanded, static_cast<std::uint32_t>(data.size()))
                                           : stats)));

    std::vector<std::byte> packed;
    PackScratch scratch;
    REQUIRE(ok(pack_block(streams, base, config.lit_ctx_bits > 0, config.lit_ctx_bits,
                          config.lanes, config.sparse_tables, nullptr, scratch, packed)));
    return packed.size();
}

}  // namespace
}  // namespace digamma::codec::dglz2

namespace {

using dglz2_test::CodecParams;
using dglz2_test::compress_ok;
using dglz2_test::Config;
using dglz2_test::Corpus;
using dglz2_test::decompress_ok;
using dglz2_test::params_of;
using digamma::codec::dglz2::kFastParams;
using digamma::codec::dglz2::kMaxParams;
using digamma::codec::dglz2::kV2MaxLitCtxBits;
using digamma::codec::dglz2::MatchFinderParams;
using digamma::codec::dglz2::parse;
using digamma::codec::dglz2::parse_options_for;
using digamma::codec::dglz2::ParseOptions;
using digamma::codec::dglz2::Token;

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

struct MatchFinderPoint {
    std::uint32_t max_chain = 0;
    std::uint32_t nice_len = 0;
    std::uint32_t lazy = 0;
};

bool same_point(const MatchFinderPoint& left, const MatchFinderPoint& right) {
    return left.max_chain == right.max_chain && left.nice_len == right.nice_len &&
           left.lazy == right.lazy;
}

// One-at-a-time around the preset's base point plus a few combined corners
// instead of the full 7*5*4 Cartesian product.
std::vector<MatchFinderPoint> match_finder_points(const MatchFinderParams& base) {
    std::vector<MatchFinderPoint> points;
    const auto add = [&points](std::uint32_t chain, std::uint32_t nice, std::uint32_t lazy) {
        const MatchFinderPoint point{chain, nice, lazy};
        const auto existing = std::find_if(
            points.begin(), points.end(),
            [&point](const MatchFinderPoint& other) { return same_point(other, point); });
        if (existing == points.end()) {
            points.push_back(point);
        }
    };
    for (const std::uint32_t chain : {8u, 16u, 32u, 64u, 128u, 256u, 512u}) {
        add(chain, base.nice_len, base.lazy);
    }
    for (const std::uint32_t nice : {16u, 32u, 64u, 96u, 128u}) {
        add(base.max_chain, nice, base.lazy);
    }
    for (const std::uint32_t lazy : {0u, 1u, 2u, 3u}) {
        add(base.max_chain, base.nice_len, lazy);
    }
    add(16u, 64u, 1u);
    add(32u, 96u, 2u);
    add(64u, 128u, 3u);
    add(512u, 128u, 3u);
    return points;
}

std::vector<Corpus> match_finder_corpora() {
    std::vector<Corpus> out = sweep_corpora();
    out.push_back({"prose_1m", dglz2_test::prose_bytes(1u << 20)});
    return out;
}

struct MatchFinderSweepRow {
    MatchFinderPoint point;
    std::size_t payload = 0;
    double parse_ms = 0;
};

MatchFinderSweepRow measure_match_finder_point(const Corpus& corpus, const Config& config,
                                                const ParseOptions& base_options,
                                                const MatchFinderPoint& point, int rounds) {
    ParseOptions options = base_options;
    options.match_finder = MatchFinderParams{point.max_chain, point.nice_len, point.lazy};
    std::vector<Token> tokens;
    double best = 1e18;
    for (int round = 0; round < rounds; ++round) {
        const auto start = std::chrono::steady_clock::now();
        tokens = parse(corpus.data, options);
        const auto stop = std::chrono::steady_clock::now();
        const double elapsed = std::chrono::duration<double, std::milli>(stop - start).count();
        best = elapsed < best ? elapsed : best;
    }
    const std::size_t payload =
        digamma::codec::dglz2::packed_payload_size(corpus.data, config, tokens);
    return MatchFinderSweepRow{point, payload, best};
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

TEST(match_finder_sweep_report) {
    if (!sweep_enabled()) {
        return;
    }
    constexpr int kParseRounds = 5;
    std::cout << "\n[sweep] DGLZ2 match-finder parameter sweep (DIGAMMA_SWEEP=1), best of "
              << kParseRounds << " parses\n";
    std::cout << "[sweep] features forced: adaptive=0 rep=1 lit_ctx=3 "
                 "segment_shift=0 lanes=8 sparse=1\n";
    std::cout << "[sweep] " << std::left << std::setw(12) << "corpus" << std::setw(7) << "preset"
              << std::right << std::setw(7) << "chain" << std::setw(6) << "nice"
              << std::setw(6) << "lazy" << std::setw(11) << "payload"
              << std::setw(11) << "parse_ms" << std::setw(9) << "gain%\n";

    for (const Corpus& corpus : match_finder_corpora()) {
        for (const bool use_max : {false, true}) {
            Config config;
            config.max = use_max;
            config.adaptive = false;  // isolate the match-finder parameters
            config.rep = true;
            config.lit_ctx_bits = kV2MaxLitCtxBits;
            const ParseOptions base_options = parse_options_for(config);
            const MatchFinderParams base = use_max ? kMaxParams : kFastParams;
            const std::vector<MatchFinderPoint> points = match_finder_points(base);

            std::vector<MatchFinderSweepRow> rows;
            rows.reserve(points.size());
            for (const MatchFinderPoint& point : points) {
                rows.push_back(
                    measure_match_finder_point(corpus, config, base_options, point, kParseRounds));
            }
            const MatchFinderPoint base_point{base.max_chain, base.nice_len, base.lazy};
            const auto base_it = std::find_if(
                rows.begin(), rows.end(),
                [&base_point](const MatchFinderSweepRow& row) {
                    return same_point(row.point, base_point);
                });
            REQUIRE(base_it != rows.end());
            const std::size_t base_payload = base_it->payload;
            REQUIRE_EQ(base_payload, compress_ok(corpus.data, config).size());

            const MatchFinderSweepRow* best = &*base_it;
            for (const MatchFinderSweepRow& row : rows) {
                const double gain = base_payload == 0
                                         ? 0.0
                                         : 100.0 *
                                               (static_cast<double>(base_payload) -
                                                static_cast<double>(row.payload)) /
                                               static_cast<double>(base_payload);
                std::cout << "[sweep] " << std::left << std::setw(12) << corpus.name
                          << std::setw(7) << (use_max ? "max" : "fast") << std::right
                          << std::setw(7) << row.point.max_chain << std::setw(6)
                          << row.point.nice_len << std::setw(6) << row.point.lazy
                          << std::setw(11) << row.payload << std::setw(11) << std::fixed
                          << std::setprecision(3) << row.parse_ms << std::setw(8)
                          << std::setprecision(2) << gain << "%\n";
                if (row.payload < best->payload ||
                    (row.payload == best->payload && row.parse_ms < best->parse_ms)) {
                    best = &row;
                }
            }
            const double best_gain =
                base_payload == 0
                    ? 0.0
                    : 100.0 * (static_cast<double>(base_payload) -
                               static_cast<double>(best->payload)) /
                          static_cast<double>(base_payload);
            std::cout << "[sweep]   best " << std::left << std::setw(12) << corpus.name
                      << std::setw(5) << (use_max ? "max" : "fast") << std::right
                      << " chain=" << best->point.max_chain << " nice=" << best->point.nice_len
                      << " lazy=" << best->point.lazy << " payload=" << best->payload
                      << " parse_ms=" << std::fixed << std::setprecision(3) << best->parse_ms
                      << " gain=" << std::setprecision(2) << best_gain << "%"
                      << " base_parse_ms=" << std::setprecision(3) << base_it->parse_ms << '\n';
        }
    }
}
