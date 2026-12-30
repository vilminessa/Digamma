// Parameter sweep reports for DGLZ2: first segment_shift x lanes x adaptive x
// max, then the MatchFinderParams presets (max_chain, nice_len, lazy) through
// the internal parse+pack probe. Every combination is compressed and checked;
// one [sweep] line per (corpus, combination) reports the payload size and the
// timing. The [sweep] prefix is deliberately not [ratio]: bench/perf_gate.py
// parses [ratio] lines and must not see these numbers.
//
// The sweep is slow (144 segment/lanes configurations, a 245-row match-finder
// grid and a 16-corpus fast/max/optimal preset trial), so it runs only when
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
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <string>
#include <utility>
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
#define compress_with_match_finder sweep_probe_compress_with_match_finder
#define compress_into sweep_probe_compress_into
#define decode_token_streams sweep_probe_decode_token_streams
#define decompress sweep_probe_decompress
#define decompress_into sweep_probe_decompress_into
#define decompress_into_limited sweep_probe_decompress_into_limited
#define params_of sweep_probe_params_of
#define reconstruct sweep_probe_reconstruct
#include "dglz2.cpp"
#undef compress
#undef compress_with_match_finder
#undef compress_into
#undef decode_token_streams
#undef decompress
#undef decompress_into
#undef decompress_into_limited
#undef params_of
#undef reconstruct

namespace digamma::codec::dglz2 {
namespace {

// Exact payload for a token sequence, mirroring encode_phases_once in
// ratio_test.cpp (adaptive off, requested features forced).
std::vector<std::byte> packed_payload(std::span<const std::byte> data, const Config& config,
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
    return packed;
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
    std::vector<std::byte> payload;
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
    std::vector<std::byte> payload =
        digamma::codec::dglz2::packed_payload(corpus.data, config, tokens);
    return MatchFinderSweepRow{point, std::move(payload), best};
}

Config match_finder_config(bool use_max) {
    Config config;
    config.max = use_max;
    config.lanes = digamma::codec::rans::kDefaultLanes;
    config.segment_shift = 0;
    config.max_window = digamma::codec::lz::kMaxWindow;
    config.max_block_size = digamma::codec::dglz2::kMaxBlockSize;
    config.rep = true;
    config.lit_ctx_bits = kV2MaxLitCtxBits;
    config.adaptive = false;
    config.parse_mode = digamma::codec::dglz2::ParseMode::kAuto;
    config.optimal_window = 4096;
    config.sparse_tables = true;
    return config;
}

// The same 16 corpora the ratio report covers: corpora() plus the large
// 256 KiB..4 MiB entries.
std::vector<Corpus> preset_trial_corpora() {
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

struct TimedPayload {
    std::vector<std::byte> bytes;
    double ms = 0;
};

TimedPayload compress_best_of(const std::vector<std::byte>& data, const Config& config, int rounds) {
    TimedPayload result;
    double best = 1e18;
    for (int round = 0; round < rounds; ++round) {
        const auto start = std::chrono::steady_clock::now();
        result.bytes = compress_ok(data, config);
        const auto stop = std::chrono::steady_clock::now();
        const double elapsed = std::chrono::duration<double, std::milli>(stop - start).count();
        best = elapsed < best ? elapsed : best;
    }
    result.ms = best;
    return result;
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
    const Config feature_config = match_finder_config(false);
    std::cout << "\n[sweep] DGLZ2 match-finder parameter sweep (DIGAMMA_SWEEP=1), best of "
              << kParseRounds << " parses\n";
    std::cout << "[sweep] features forced: adaptive=" << (feature_config.adaptive ? 1 : 0)
              << " rep=" << (feature_config.rep ? 1 : 0)
              << " lit_ctx=" << static_cast<int>(feature_config.lit_ctx_bits)
              << " segment_shift=" << static_cast<int>(feature_config.segment_shift)
              << " lanes=" << feature_config.lanes
              << " sparse=" << (feature_config.sparse_tables ? 1 : 0) << '\n';
    std::cout << "[sweep] " << std::left << std::setw(12) << "corpus" << std::setw(7) << "preset"
              << std::right << std::setw(7) << "chain" << std::setw(6) << "nice"
              << std::setw(6) << "lazy" << std::setw(11) << "payload"
              << std::setw(11) << "parse_ms" << std::setw(9) << "gain%\n";

    for (const Corpus& corpus : match_finder_corpora()) {
        for (const bool use_max : {false, true}) {
            const Config config = match_finder_config(use_max);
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
            const std::size_t base_payload = base_it->payload.size();
            REQUIRE(base_it->payload == compress_ok(corpus.data, config));

            const MatchFinderSweepRow* best = &*base_it;
            for (const MatchFinderSweepRow& row : rows) {
                const double gain = base_payload == 0
                                         ? 0.0
                                         : 100.0 *
                                               (static_cast<double>(base_payload) -
                                                static_cast<double>(row.payload.size())) /
                                               static_cast<double>(base_payload);
                std::cout << "[sweep] " << std::left << std::setw(12) << corpus.name
                          << std::setw(7) << (use_max ? "max" : "fast") << std::right
                          << std::setw(7) << row.point.max_chain << std::setw(6)
                          << row.point.nice_len << std::setw(6) << row.point.lazy
                          << std::setw(11) << row.payload.size() << std::setw(11) << std::fixed
                          << std::setprecision(3) << row.parse_ms << std::setw(8)
                          << std::setprecision(2) << gain << "%\n";
                if (row.payload.size() < best->payload.size() ||
                    (row.payload.size() == best->payload.size() &&
                     row.parse_ms < best->parse_ms)) {
                    best = &row;
                }
            }
            const double best_gain =
                base_payload == 0
                    ? 0.0
                    : 100.0 * (static_cast<double>(base_payload) -
                               static_cast<double>(best->payload.size())) /
                          static_cast<double>(base_payload);
            std::cout << "[sweep]   best " << std::left << std::setw(12) << corpus.name
                      << std::setw(5) << (use_max ? "max" : "fast") << std::right
                      << " chain=" << best->point.max_chain << " nice=" << best->point.nice_len
                      << " lazy=" << best->point.lazy << " payload=" << best->payload.size()
                      << " parse_ms=" << std::fixed << std::setprecision(3) << best->parse_ms
                      << " gain=" << std::setprecision(2) << best_gain << "%"
                      << " base_parse_ms=" << std::setprecision(3) << base_it->parse_ms << '\n';
        }
    }
}

TEST(preset_trial_sweep_report) {
    if (!sweep_enabled()) {
        return;
    }
    constexpr int kCompressRounds = 3;
    constexpr double kAggregateThreshold = 0.3;
    const Config fast_config;
    Config max_config;
    max_config.max = true;
    Config optimal_config;
    optimal_config.max = true;
    optimal_config.parse_mode = digamma::codec::dglz2::ParseMode::kOptimal;

    std::cout << "\n[sweep] DGLZ2 fast-vs-max preset trial (DIGAMMA_SWEEP=1), best of "
              << kCompressRounds << " compresses\n";
    std::cout << "[sweep] fast: Config{} (adaptive=" << (fast_config.adaptive ? 1 : 0)
              << " max=" << (fast_config.max ? 1 : 0)
              << "); max: max=" << (max_config.max ? 1 : 0)
              << " adaptive=" << (max_config.adaptive ? 1 : 0)
              << "); optimal: max=" << (optimal_config.max ? 1 : 0)
              << " parse_mode=Optimal\n";
    std::cout << "[sweep] " << std::left << std::setw(12) << "corpus"
              << std::right << std::setw(10) << "fast" << std::setw(10) << "max"
              << std::setw(10) << "optimal" << std::setw(10) << "min_gain%"
              << std::setw(10) << "fast_ms" << std::setw(10) << "max_ms\n";

    std::size_t total_fast = 0;
    std::size_t total_min = 0;
    int fast_wins = 0;
    int max_wins = 0;
    int optimal_wins = 0;
    for (const Corpus& corpus : preset_trial_corpora()) {
        const auto size = static_cast<std::uint32_t>(corpus.data.size());
        const TimedPayload fast = compress_best_of(corpus.data, fast_config, kCompressRounds);
        const TimedPayload max = compress_best_of(corpus.data, max_config, kCompressRounds);
        const std::vector<std::byte> optimal = compress_ok(corpus.data, optimal_config);

        REQUIRE(decompress_ok(fast.bytes, size, params_of(fast_config)) == corpus.data);
        REQUIRE(decompress_ok(max.bytes, size, params_of(max_config)) == corpus.data);
        REQUIRE(decompress_ok(optimal, size, params_of(optimal_config)) == corpus.data);

        const std::size_t fast_bytes = fast.bytes.size();
        const std::size_t max_bytes = max.bytes.size();
        const std::size_t optimal_bytes = optimal.size();
        const std::size_t minimum = std::min({fast_bytes, max_bytes, optimal_bytes});
        const double gain =
            fast_bytes == 0
                ? 0.0
                : 100.0 * static_cast<double>(fast_bytes - minimum) /
                      static_cast<double>(fast_bytes);
        total_fast += fast_bytes;
        total_min += minimum;
        if (fast_bytes <= max_bytes && fast_bytes <= optimal_bytes) {
            ++fast_wins;
        } else if (max_bytes <= optimal_bytes) {
            ++max_wins;
        } else {
            ++optimal_wins;
        }
        std::cout << "[sweep] " << std::left << std::setw(12) << corpus.name << std::right
                  << std::setw(10) << fast_bytes << std::setw(10) << max_bytes
                  << std::setw(10) << optimal_bytes << std::setw(10) << std::fixed
                  << std::setprecision(2) << gain << "%" << std::setw(10)
                  << std::setprecision(3) << fast.ms << std::setw(10) << max.ms << '\n';
    }
    const double aggregate_gain =
        total_fast == 0
            ? 0.0
            : 100.0 * static_cast<double>(total_fast - total_min) /
                  static_cast<double>(total_fast);
    std::cout << "[sweep] preset trial aggregate: fast=" << total_fast
              << " B min=" << total_min << " B gain=" << std::fixed << std::setprecision(2)
              << aggregate_gain << "%\n";
    std::cout << "[sweep] preset trial verdict: pays_off="
              << (aggregate_gain >= kAggregateThreshold ? "YES" : "NO")
              << " aggregate_threshold=" << std::setprecision(1) << kAggregateThreshold << "%"
              << " no_corpus_worse_than_fast=YES (min includes fast)"
              << " min_winners fast=" << fast_wins << " max=" << max_wins
              << " optimal=" << optimal_wins << '\n';
}

TEST(optimal_parse_sweep_report) {
    if (!sweep_enabled()) {
        return;
    }
    constexpr int kCompressRounds = 1;

    const std::vector<Corpus> corpora = {
        {"text_256k", dglz2_test::text_bytes(256 * 1024)},
        {"prose_256k", dglz2_test::prose_bytes(256 * 1024)},
        {"prose_1m", dglz2_test::prose_bytes(1u << 20)},
        {"prose_4m", dglz2_test::prose_bytes(4u << 20)},
        {"json_256k", dglz2_test::repeat_to(dglz2_test::json_bytes(), 256 * 1024)},
        {"json_1m", dglz2_test::repeat_to(dglz2_test::json_bytes(), 1u << 20)},
        {"mixed_200k", dglz2_test::mixed_bytes()},
        {"rep_records", dglz2_test::rep_bytes(64 * 1024)},
    };
    const std::vector<std::uint32_t> windows = {1024u, 4096u, 8192u, 16384u, 32768u, 65536u};

    struct NamedConfig {
        std::string name;
        Config config;
    };
    std::vector<NamedConfig> configs;
    configs.push_back({"fast", Config{}});
    {
        Config c;
        c.max = true;
        configs.push_back({"max", c});
    }
    for (const std::uint32_t window : windows) {
        Config c;
        c.max = true;
        c.parse_mode = digamma::codec::dglz2::ParseMode::kOptimal;
        c.optimal_window = window;
        const std::string label =
            window >= 1024u && (window % 1024u) == 0
                ? ("opt" + std::to_string(window / 1024u) + "k")
                : ("opt" + std::to_string(window));
        configs.push_back({label, c});
    }
    // Optional: fast preset with optimal parse to see parse-only effect.
    {
        Config c;
        c.max = false;
        c.parse_mode = digamma::codec::dglz2::ParseMode::kOptimal;
        c.optimal_window = 4096;
        configs.push_back({"fastopt4k", c});
    }

    std::cout << "\n[sweep] DGLZ2 optimal-parse window sweep (DIGAMMA_SWEEP=1), best of "
              << kCompressRounds << " compresses\n";
    std::cout << "[sweep] columns: corpus, fast, max, opt1k, opt4k, opt8k, opt16k, opt32k, opt64k, fastopt4k, gain_vs_fast_best%, best_name, best_ms\n";

    std::size_t aggregate_fast = 0;
    std::size_t aggregate_best = 0;
    std::size_t aggregate_max = 0;

    for (const Corpus& corpus : corpora) {
        const auto size = static_cast<std::uint32_t>(corpus.data.size());
        struct Row {
            std::string name;
            std::size_t bytes = 0;
            double ms = 0.0;
        };
        std::vector<Row> rows;
        rows.reserve(configs.size());

        for (const NamedConfig& named : configs) {
            const TimedPayload payload = compress_best_of(corpus.data, named.config, kCompressRounds);
            REQUIRE(decompress_ok(payload.bytes, size, params_of(named.config)) == corpus.data);
            rows.push_back({named.name, payload.bytes.size(), payload.ms});
        }

        const Row* fast_row = nullptr;
        const Row* max_row = nullptr;
        const Row* best_row = &rows.front();
        for (const Row& row : rows) {
            if (row.name == "fast") {
                fast_row = &row;
            }
            if (row.name == "max") {
                max_row = &row;
            }
            if (row.bytes < best_row->bytes ||
                (row.bytes == best_row->bytes && row.ms < best_row->ms)) {
                best_row = &row;
            }
        }
        REQUIRE(fast_row != nullptr);
        REQUIRE(max_row != nullptr);

        const double gain_vs_fast =
            fast_row->bytes == 0
                ? 0.0
                : 100.0 * static_cast<double>(fast_row->bytes - best_row->bytes) /
                      static_cast<double>(fast_row->bytes);

        aggregate_fast += fast_row->bytes;
        aggregate_best += best_row->bytes;
        aggregate_max += max_row->bytes;

        std::cout << "[sweep] " << std::left << std::setw(12) << corpus.name << std::right;
        for (const Row& row : rows) {
            // Print main columns in fixed order; fastopt4k appended.
            std::cout << " " << std::setw(10) << row.name << "=" << std::setw(8) << row.bytes
                      << " (" << std::fixed << std::setprecision(1) << std::setw(7) << row.ms << "ms)";
        }
        std::cout << " | gain_vs_fast_best=" << std::fixed << std::setprecision(2) << gain_vs_fast
                  << "% best=" << best_row->name << " best_ms=" << std::setprecision(1)
                  << best_row->ms << "ms\n";

        // Compact requested table line.
        auto bytes_of = [&rows](const std::string& name) -> std::size_t {
            for (const Row& row : rows) {
                if (row.name == name) {
                    return row.bytes;
                }
            }
            return 0;
        };
        std::cout << "[sweep] table " << std::left << std::setw(12) << corpus.name << std::right
                  << std::setw(10) << bytes_of("fast")
                  << std::setw(10) << bytes_of("max")
                  << std::setw(10) << bytes_of("opt1k")
                  << std::setw(10) << bytes_of("opt4k")
                  << std::setw(10) << bytes_of("opt8k")
                  << std::setw(10) << bytes_of("opt16k")
                  << std::setw(10) << bytes_of("opt32k")
                  << std::setw(10) << bytes_of("opt64k")
                  << std::setw(10) << std::fixed << std::setprecision(2) << gain_vs_fast << "%"
                  << std::setw(10) << std::setprecision(1) << best_row->ms << "ms"
                  << "  best=" << best_row->name << '\n';
    }

    const double aggregate_gain =
        aggregate_fast == 0
            ? 0.0
            : 100.0 * static_cast<double>(aggregate_fast - aggregate_best) /
                  static_cast<double>(aggregate_fast);
    const double aggregate_max_gain =
        aggregate_fast == 0
            ? 0.0
            : 100.0 * static_cast<double>(aggregate_fast - aggregate_max) /
                  static_cast<double>(aggregate_fast);
    std::cout << "[sweep] optimal_parse aggregate: fast=" << aggregate_fast
              << " B max=" << aggregate_max << " B best=" << aggregate_best
              << " B gain_vs_fast_best=" << std::fixed << std::setprecision(2) << aggregate_gain
              << "% max_gain_vs_fast=" << std::setprecision(2) << aggregate_max_gain << "%\n";
}


TEST(lit_ctx_sweep_report) {
    if (!sweep_enabled()) {
        return;
    }
    constexpr int kCompressRounds = 1;

    std::vector<Corpus> corpora;
    corpora.push_back({"text_256k", dglz2_test::text_bytes(256 * 1024)});
    corpora.push_back({"prose_256k", dglz2_test::prose_bytes(256 * 1024)});
    corpora.push_back({"prose_1m", dglz2_test::prose_bytes(1u << 20)});
    corpora.push_back({"prose_4m", dglz2_test::prose_bytes(4u << 20)});
    corpora.push_back({"json_256k", dglz2_test::repeat_to(dglz2_test::json_bytes(), 256 * 1024)});
    corpora.push_back({"json_1m", dglz2_test::repeat_to(dglz2_test::json_bytes(), 1u << 20)});
    corpora.push_back({"mixed_200k", dglz2_test::mixed_bytes()});
    corpora.push_back({"rep_records", dglz2_test::rep_bytes(64 * 1024)});
    corpora.push_back({"random_64k", dglz2_test::random_bytes(64 * 1024, 0xC0FFEEu)});

    std::cout << "\n[sweep] DGLZ2 lit_ctx_bits sweep (DIGAMMA_SWEEP=1), best of "
              << kCompressRounds << " compresses\n";
    std::cout << "[sweep] base: max=true, rest defaults (adaptive=true, sparse_tables=true, "
              << "parse_mode=Auto, optimal_window=65536). litN sets lit_ctx_bits=N.\n";
    std::cout << "[sweep] " << std::left << std::setw(12) << "corpus" << std::right
              << std::setw(10) << "max_def"
              << std::setw(10) << "lit0"
              << std::setw(10) << "lit1"
              << std::setw(10) << "lit2"
              << std::setw(10) << "lit3"
              << std::setw(10) << "lit4"
              << std::setw(10) << "lit5"
              << std::setw(10) << "lit6"
              << std::setw(10) << "lit7"
              << std::setw(10) << "lit8"
              << std::setw(10) << "best"
              << std::setw(12) << "gain_lit3%"
              << std::setw(12) << "best_ms" << "\n";

    std::size_t agg_max_def = 0;
    std::size_t agg_lit[9] = {};
    std::size_t agg_best = 0;

    for (const Corpus& corpus : corpora) {
        const auto size = static_cast<std::uint32_t>(corpus.data.size());

        auto measure = [&](const Config& config) -> TimedPayload {
            const TimedPayload payload = compress_best_of(corpus.data, config, kCompressRounds);
            REQUIRE(decompress_ok(payload.bytes, size, params_of(config)) == corpus.data);
            return payload;
        };

        Config max_def;
        max_def.max = true;
        const TimedPayload max_def_payload = measure(max_def);
        agg_max_def += max_def_payload.bytes.size();

        std::array<TimedPayload, 9> lit_payloads;
        for (int bits = 0; bits <= 8; ++bits) {
            Config config;
            config.max = true;
            config.lit_ctx_bits = static_cast<std::uint8_t>(bits);
            lit_payloads[static_cast<std::size_t>(bits)] = measure(config);
            agg_lit[bits] += lit_payloads[static_cast<std::size_t>(bits)].bytes.size();
        }

        // Sanity: max_def uses Config defaults, so it should match the default lit_ctx_bits.
        const std::size_t default_bits = static_cast<std::size_t>(Config{}.lit_ctx_bits);
        REQUIRE(default_bits <= 8);
        REQUIRE(max_def_payload.bytes.size() == lit_payloads[default_bits].bytes.size());

        std::size_t best_bytes = lit_payloads[0].bytes.size();
        int best_bits = 0;
        double best_ms = lit_payloads[0].ms;
        for (int bits = 0; bits <= 8; ++bits) {
            const std::size_t bytes = lit_payloads[static_cast<std::size_t>(bits)].bytes.size();
            if (bytes < best_bytes || (bytes == best_bytes && lit_payloads[static_cast<std::size_t>(bits)].ms < best_ms)) {
                best_bytes = bytes;
                best_bits = bits;
                best_ms = lit_payloads[static_cast<std::size_t>(bits)].ms;
            }
        }
        agg_best += best_bytes;

        const std::size_t lit3_bytes = lit_payloads[3].bytes.size();
        const double gain_vs_lit3 =
            lit3_bytes == 0
                ? 0.0
                : 100.0 * static_cast<double>(static_cast<std::int64_t>(lit3_bytes) -
                                              static_cast<std::int64_t>(best_bytes)) /
                      static_cast<double>(lit3_bytes);

        std::cout << "[sweep] " << std::left << std::setw(12) << corpus.name << std::right
                  << std::setw(10) << max_def_payload.bytes.size();
        for (int bits = 0; bits <= 8; ++bits) {
            std::cout << std::setw(10) << lit_payloads[static_cast<std::size_t>(bits)].bytes.size();
        }
        std::cout << std::setw(10) << ("lit" + std::to_string(best_bits))
                  << std::setw(11) << std::fixed << std::setprecision(3) << gain_vs_lit3 << "%"
                  << std::setw(11) << std::setprecision(1) << best_ms << "ms"
                  << "\n";
    }

    std::cout << "[sweep] " << std::left << std::setw(12) << "AGGREGATE" << std::right
              << std::setw(10) << agg_max_def;
    std::size_t agg_best_bits_bytes = agg_lit[0];
    int agg_best_bits = 0;
    for (int bits = 0; bits <= 8; ++bits) {
        std::cout << std::setw(10) << agg_lit[bits];
        if (agg_lit[bits] < agg_best_bits_bytes) {
            agg_best_bits_bytes = agg_lit[bits];
            agg_best_bits = bits;
        }
    }
    const double agg_gain_vs_lit3 =
        agg_lit[3] == 0
            ? 0.0
            : 100.0 * static_cast<double>(static_cast<std::int64_t>(agg_lit[3]) -
                                          static_cast<std::int64_t>(agg_best_bits_bytes)) /
                  static_cast<double>(agg_lit[3]);
    std::cout << std::setw(10) << ("lit" + std::to_string(agg_best_bits))
              << std::setw(11) << std::fixed << std::setprecision(3) << agg_gain_vs_lit3 << "%"
              << std::setw(11) << "-"
              << "\n";
    std::cout << "[sweep] aggregate bytes: max_def=" << agg_max_def
              << " lit3=" << agg_lit[3] << " best=lit" << agg_best_bits
              << " (" << agg_best_bits_bytes << ") gain_vs_lit3=" << std::fixed
              << std::setprecision(3) << agg_gain_vs_lit3 << "%\n";
}
