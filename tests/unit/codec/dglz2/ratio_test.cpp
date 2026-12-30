// Ratio, stream-distribution and phase-timing report: DGLZ2 against DGLZ v1
// on the same corpora. The numbers are informational (printed, not asserted);
// the only hard checks are that every payload round-trips and that the timing
// probe reproduces compress() byte for byte.
//
// Timing runs are configurable through DIGAMMA_TIMING_RUNS (default 5).
// DIGAMMA_ORDER1_GATE=1 enables the strict MDE gate (see order1_ratio_report).
// DIGAMMA_ORDER1_JSON=<path> writes the order-1 gain/MDE summary as JSON.

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "dglz2_test_support.hpp"
#include "digamma/codec/dglz/dglz.hpp"
#include "digamma/codec/dglz/params.hpp"

// --- Phase-timing probe -----------------------------------------------------
//
// The phases of DGLZ2 compression (parse, stream split, table build, rANS
// pack) are anonymous-namespace helpers of src/codec/dglz2/dglz2.cpp: no
// public symbol exposes them, and the codec must not grow timing hooks. This
// TU therefore includes that translation unit a second time with its public
// entry points renamed: the helpers become local to this TU and the probe
// below calls the very same functions the codec runs, in the same order. The
// production copy stays linked, and the probe checks that both copies produce
// identical payloads and decoded bytes.
//
// Every header dglz2.cpp includes is pre-included first, so the rename macros
// only rewrite names inside that file's own body.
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

// decode_impl() calls reconstruct() before its definition, relying on the
// declaration in token_block.hpp. That declaration keeps the real name (it was
// included above), so the renamed copy gets an equivalent one.
// The overloads of the renamed entry points are declared here too: dglz2.cpp
// calls them before their definitions, and the header declarations above keep
// the real names.
namespace digamma::codec::dglz2 {
[[nodiscard]] Status dglz2_probe_reconstruct(const TokenBlock& block, const CodecParams& params,
                                            std::vector<std::byte>& out);
[[nodiscard]] Result dglz2_probe_compress(std::span<const std::byte> data, const Config& config,
                                         Backend* entropy_backend);
[[nodiscard]] Result dglz2_probe_compress(std::span<const std::byte> data, const Config& config,
                                         Backend* entropy_backend, ParseBackend* parse_backend);
[[nodiscard]] Result dglz2_probe_decompress(std::span<const std::byte> payload,
                                           std::uint32_t expected_size, const CodecParams& params,
                                           std::uint32_t max_block_size,
                                           Backend* entropy_backend);
[[nodiscard]] Result dglz2_probe_decompress(std::span<const std::byte> payload,
                                           std::uint32_t expected_size, const Config& config,
                                           Backend* entropy_backend);
[[nodiscard]] Status dglz2_probe_decode_token_streams(std::span<const std::byte> payload,
                                                     std::uint32_t expected_size,
                                                     const CodecParams& params, TokenBlock& out,
                                                     std::uint32_t max_block_size,
                                                     Backend* entropy_backend);
[[nodiscard]] Status dglz2_probe_decompress_into(std::span<const std::byte> payload,
                                                std::span<std::byte> out,
                                                const CodecParams& params,
                                                std::uint32_t max_block_size,
                                                BlockBackend* block_backend) noexcept;
}  // namespace digamma::codec::dglz2

#define compress dglz2_probe_compress
#define compress_with_match_finder dglz2_probe_compress_with_match_finder
#define compress_into dglz2_probe_compress_into
#define decode_token_streams dglz2_probe_decode_token_streams
#define decompress dglz2_probe_decompress
#define decompress_into dglz2_probe_decompress_into
#define decompress_into_limited dglz2_probe_decompress_into_limited
#define params_of dglz2_probe_params_of
#define reconstruct dglz2_probe_reconstruct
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

using Clock = std::chrono::steady_clock;

double ms_since(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

struct EncodePhases {
    double parse_ms = 0;
    double streams_ms = 0;
    double tables_ms = 0;
    double pack_ms = 0;   // pack_block as a whole (includes the tables)
    double total_ms = 0;  // the codec's compress()
};

// Mirrors the single-candidate path of compress_impl (adaptive off) and times
// each stage. The packed bytes are compared with compress() at the end.
EncodePhases encode_phases_once(std::span<const std::byte> data, const Config& config) {
    EncodePhases phases;

    // The production option assembly, shared with compress_impl: the probe
    // cannot drift from the codec's parse settings (hash table included).
    const ParseOptions parse_options = parse_options_for(config);

    Clock::time_point start = Clock::now();
    const std::vector<Token> tokens = parse(data, parse_options);
    phases.parse_ms = ms_since(start);

    BlockHeader base;
    base.version = kFormatVersion;
    base.flags = kHdrFlagWindowBlock;
    base.uncompressed_size = static_cast<std::uint32_t>(data.size());
    base.segment_shift = config.segment_shift;
    base.num_segments = num_segments(static_cast<std::uint32_t>(data.size()), config.segment_shift);

    start = Clock::now();
    const BlockStats stats = stats_of(tokens, static_cast<std::uint32_t>(data.size()));
    std::vector<Token> expanded;
    const bool expansion_differs = expand_short_matches(tokens, expanded);
    const bool use_expanded = !config.rep && expansion_differs;
    TokenStreams streams;
    REQUIRE(ok(build_streams(use_expanded ? expanded : tokens, data, config, config.rep, streams,
                             use_expanded ? stats_of(expanded, static_cast<std::uint32_t>(data.size()))
                                          : stats)));
    phases.streams_ms = ms_since(start);

    // The same model build pack_block performs, timed on its own.
    const std::uint8_t mask = stream_mask_of(streams);
    std::array<rans::FrequencyTable, dglz2::kStreamCount> tables{};
    LitModel lit_model;
    start = Clock::now();
    for (std::size_t index = 1; index < dglz2::kStreamCount; ++index) {
        if ((mask & stream_bit(index)) == 0) {
            continue;
        }
        REQUIRE(ok(build_table(streams.data[index], tables[index])));
    }
    if ((mask & stream_bit(0)) != 0) {
        if (config.lit_ctx_bits > 0) {
            REQUIRE(ok(build_lit_model(streams, config.lit_ctx_bits, config.sparse_tables, lit_model)));
        } else {
            REQUIRE(ok(build_table(streams.data[0], tables[0])));
        }
    }
    phases.tables_ms = ms_since(start);

    std::vector<std::byte> packed;
    PackScratch pack_scratch;
    start = Clock::now();
    REQUIRE(ok(pack_block(streams, base, config.lit_ctx_bits > 0, config.lit_ctx_bits, config.lanes,
                          config.sparse_tables, nullptr, pack_scratch, packed)));
    phases.pack_ms = ms_since(start);

    start = Clock::now();
    const Result real = compress(data, config);
    phases.total_ms = ms_since(start);
    REQUIRE_EQ(real.status, Status::kOk);
    REQUIRE(packed == real.bytes);
    return phases;
}

struct DecodePhases {
    double entropy_ms = 0;  // header, tables, LUTs, frames, rANS decode
    double rebuild_ms = 0;  // LZ reconstruction
    double total_ms = 0;    // the codec's decompress()
};

// The decoder keeps its stages as public internal seams (token_block.hpp), so
// these are the codec's own functions with no probe copy involved.
DecodePhases decode_phases_once(std::span<const std::byte> payload, std::uint32_t size,
                                const CodecParams& params) {
    DecodePhases phases;
    TokenBlock block;
    Clock::time_point start = Clock::now();
    REQUIRE(ok(decode_token_streams(payload, size, params, block)));
    phases.entropy_ms = ms_since(start);

    std::vector<std::byte> out;
    start = Clock::now();
    REQUIRE(ok(reconstruct(block, params, out)));
    phases.rebuild_ms = ms_since(start);

    start = Clock::now();
    const Result real = decompress(payload, size, params);
    phases.total_ms = ms_since(start);
    REQUIRE_EQ(real.status, Status::kOk);
    REQUIRE(out == real.bytes);
    return phases;
}

}  // namespace
}  // namespace digamma::codec::dglz2

namespace {

using dglz2_test::compress_ok;
using dglz2_test::Config;
using dglz2_test::Corpus;
using dglz2_test::decompress_ok;
using dglz2_test::params_of;
using digamma::codec::dglz2::kV2MaxLitCtxBits;
using digamma::codec::dglz2::kStreamCount;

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

double median(std::vector<double> values) {
    std::sort(values.begin(), values.end());
    const std::size_t count = values.size();
    if (count == 0) {
        return 0.0;
    }
    if (count % 2 != 0) {
        return values[count / 2];
    }
    return 0.5 * (values[count / 2 - 1] + values[count / 2]);
}

// DIGAMMA_TIMING_RUNS, default 5. A non-positive or unparsable value keeps the
// default; the upper bound only guards against absurd runtimes.
int timing_runs() {
    constexpr int kDefault = 5;
    long parsed = 0;
#if defined(_MSC_VER)
    char* value = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&value, &length, "DIGAMMA_TIMING_RUNS") == 0 && value != nullptr) {
        parsed = std::strtol(value, nullptr, 10);
    }
    std::free(value);
#else
    if (const char* value = std::getenv("DIGAMMA_TIMING_RUNS"); value != nullptr) {
        parsed = std::strtol(value, nullptr, 10);
    }
#endif
    if (parsed <= 0) {
        return kDefault;
    }
    return static_cast<int>(std::min<long>(parsed, 1000));
}

void timing_row(const char* label, double ms, std::size_t bytes) {
    const double seconds = ms / 1000.0;
    const double mb_per_s = seconds > 0.0 ? static_cast<double>(bytes) / 1e6 / seconds : 0.0;
    std::cout << "[timing]   " << std::left << std::setw(16) << label << std::right << std::fixed
              << std::setprecision(3) << std::setw(9) << ms << " ms" << std::setprecision(1)
              << std::setw(9) << mb_per_s << " MB/s\n";
}

void stream_distribution(const std::string& name, const std::vector<std::byte>& payload) {
    const auto layout = dglz2_test::layout_of(payload);
    const auto totals = dglz2_test::stream_totals(payload, layout);
    std::uint64_t raw_sum = 0;
    std::uint64_t comp_sum = 0;
    for (std::size_t stream = 0; stream < digamma::codec::dglz2::kStreamCount; ++stream) {
        raw_sum += totals.raw[stream];
        comp_sum += totals.comp[stream];
    }
    std::cout << "[streams] " << name << ": raw " << raw_sum << " symbols, cooked " << comp_sum << " B\n";
    std::cout << "[streams]   stream       raw    raw%    cooked  cooked%\n";
    for (std::size_t stream = 0; stream < digamma::codec::dglz2::kStreamCount; ++stream) {
        const double raw_share =
            raw_sum == 0 ? 0.0 : 100.0 * static_cast<double>(totals.raw[stream]) / static_cast<double>(raw_sum);
        const double comp_share =
            comp_sum == 0 ? 0.0 : 100.0 * static_cast<double>(totals.comp[stream]) / static_cast<double>(comp_sum);
        std::cout << "[streams]   " << std::left << std::setw(8) << dglz2_test::stream_name(stream) << std::right
                  << std::setw(9) << totals.raw[stream] << std::setw(7) << fixed(raw_share, 1) << "%"
                  << std::setw(9) << totals.comp[stream] << std::setw(8) << fixed(comp_share, 1) << "%\n";
    }
}

bool env_flag(const char* name) {
#if defined(_MSC_VER)
    char* value = nullptr;
    std::size_t length = 0;
    const bool set = _dupenv_s(&value, &length, name) == 0 && value != nullptr &&
                     std::strtol(value, nullptr, 10) != 0;
    std::free(value);
    return set;
#else
    const char* value = std::getenv(name);
    return value != nullptr && std::strtol(value, nullptr, 10) != 0;
#endif
}

std::string env_string(const char* name) {
#if defined(_MSC_VER)
    char* value = nullptr;
    std::size_t length = 0;
    std::string out;
    if (_dupenv_s(&value, &length, name) == 0 && value != nullptr) {
        out = value;
    }
    std::free(value);
    return out;
#else
    const char* value = std::getenv(name);
    return value == nullptr ? std::string{} : std::string{value};
#endif
}

std::vector<std::byte> read_file(const std::string& path) {
    std::ifstream input(path, std::ios::binary);
    REQUIRE(input.good());
    std::vector<std::byte> data;
    char buffer[1 << 16];
    while (input.read(buffer, sizeof(buffer)) || input.gcount() > 0) {
        const std::streamsize count = input.gcount();
        const auto* begin = reinterpret_cast<const std::byte*>(buffer);
        data.insert(data.end(), begin, begin + count);
    }
    return data;
}

// The sweep is slow in a Debug build, so it only runs when asked for:
// DIGAMMA_RATIO_SWEEP=1 enables it, DIGAMMA_RATIO_CORPUS=<path> appends one
// real file (for example test-data/text.txt).
std::vector<Corpus> sweep_corpora() {
    std::vector<Corpus> corpora;
    corpora.push_back({"text_256k", dglz2_test::text_bytes(256 * 1024)});
    corpora.push_back({"json_256k", dglz2_test::repeat_to(dglz2_test::json_bytes(), 256 * 1024)});
    corpora.push_back({"prose_256k", dglz2_test::prose_bytes(256 * 1024)});
    corpora.push_back({"mixed_200k", dglz2_test::mixed_bytes()});
    corpora.push_back({"rep_records", dglz2_test::rep_bytes(64 * 1024)});
    const std::string extra = env_string("DIGAMMA_RATIO_CORPUS");
    if (!extra.empty()) {
        corpora.push_back({"real_file", read_file(extra)});
    }
    return corpora;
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
    // v2 max / v2 auto use the defaults (sparse tables on since the flip); the
    // two dense columns are the explicit sparse_tables = false comparison.
    std::cout << "\n[ratio] corpus        v1 max    v2 max   v2 auto  auto gain | max dense auto dense\n";
    for (const Corpus& corpus : report_corpora()) {
        Config forced;
        forced.max = true;
        forced.adaptive = false;
        Config automatic;
        automatic.max = true;  // adaptive is the default
        Config forced_dense = forced;
        forced_dense.sparse_tables = false;
        Config auto_dense = automatic;
        auto_dense.sparse_tables = false;
        const std::size_t v1 = v1_max_size(corpus.data);
        const std::size_t v2_forced = compress_ok(corpus.data, forced).size();
        const std::size_t v2_auto = compress_ok(corpus.data, automatic).size();
        const std::size_t v2_forced_dense = compress_ok(corpus.data, forced_dense).size();
        const std::size_t v2_auto_dense = compress_ok(corpus.data, auto_dense).size();
        std::cout << "[ratio] " << std::left << std::setw(14) << corpus.name << std::right << std::setw(9)
                  << v1 << std::setw(9) << v2_forced << std::setw(10) << v2_auto << std::setw(9)
                  << fixed(gain(v1, v2_auto), 1) << "%" << std::setw(10) << v2_forced_dense
                  << std::setw(11) << v2_auto_dense << "\n";

        // The codec's own rule: auto is never worse than v1 max by more than 2%.
        REQUIRE(v2_auto * 100 <= v1 * 102);
        // The 1 MiB prose corpus must actually win by at least 5%.
        if (corpus.name == "prose_1m") {
            REQUIRE(v2_auto * 100 <= v1 * 95);
        }
    }
}

// segment_shift x lanes sweep (see sweep_corpora): the structural parameter
// choice trades ratio against decode parallelism, so the numbers are printed
// rather than asserted. Features are forced so the comparison isolates the
// structure. Gain is relative to the default segment_shift 16 / lanes 8.
TEST(config_sweep_report) {
    if (!env_flag("DIGAMMA_RATIO_SWEEP")) {
        std::cout << "\n[sweep] skipped (set DIGAMMA_RATIO_SWEEP=1 to run)\n";
        return;
    }
    constexpr std::uint32_t kSegments[] = {16, 0};
    constexpr std::uint32_t kLanes[] = {1, 2, 4, 8, 16, 32};

    std::cout << "\n[sweep] payload bytes and gain vs segment_shift=16, lanes=8\n";
    std::cout << "[sweep] corpus        preset  seg  lanes    payload     gain\n";
    for (const Corpus& corpus : sweep_corpora()) {
        for (const bool use_max : {false, true}) {
            const auto make_config = [use_max](std::uint32_t segment, std::uint32_t lanes) {
                Config config;
                config.max = use_max;
                config.adaptive = false;  // isolate the structural parameters
                config.rep = true;
                config.lit_ctx_bits = kV2MaxLitCtxBits;
                config.segment_shift = static_cast<std::uint8_t>(segment);
                config.lanes = lanes;
                return config;
            };
            const std::size_t baseline = compress_ok(corpus.data, make_config(16, 8)).size();
            std::size_t best_size = baseline;
            std::uint32_t best_segment = 16;
            std::uint32_t best_lanes = 8;
            for (const std::uint32_t segment : kSegments) {
                for (const std::uint32_t lanes : kLanes) {
                    const std::size_t size = compress_ok(corpus.data, make_config(segment, lanes)).size();
                    if (size < best_size) {
                        best_size = size;
                        best_segment = segment;
                        best_lanes = lanes;
                    }
                    std::cout << "[sweep] " << std::left << std::setw(13) << corpus.name
                              << std::setw(7) << (use_max ? "max" : "fast") << std::right
                              << std::setw(3) << segment << std::setw(7) << lanes << std::setw(10)
                              << size << std::setw(8) << fixed(gain(baseline, size), 1) << "%\n";
                }
            }
            std::cout << "[sweep]   best: seg=" << best_segment << " lanes=" << best_lanes << " ("
                      << best_size << " B, " << fixed(gain(baseline, best_size), 1) << "% vs default)\n";

            // The real default configuration (adaptive feature choice, lanes 8):
            // the structural decision must hold there too, not only with the
            // features forced above.
            const auto adaptive_size = [&corpus, use_max](std::uint32_t segment) {
                Config config;
                config.max = use_max;
                config.segment_shift = static_cast<std::uint8_t>(segment);
                return compress_ok(corpus.data, config).size();
            };
            const std::size_t adaptive_default = adaptive_size(16);
            const std::size_t adaptive_single = adaptive_size(0);
            std::cout << "[sweep]   adaptive (lanes 8): seg16=" << adaptive_default
                      << " seg0=" << adaptive_single << " gain="
                      << fixed(gain(adaptive_default, adaptive_single), 1) << "%\n";
        }
    }
}

// The entropy estimate that guides the feature chooser of large blocks must
// rank the four REP x LIT_CTX variants exactly like the packer: it only needs
// to be good enough to pick the winner, but a wrong ranking would flip
// features the wrong way. Both variants come from the same parsed tokens.
TEST(estimate_ranks_the_variants_like_the_packer) {
    using namespace digamma::codec::dglz2;
    Config config;
    config.max = true;
    const std::vector<Corpus> corpora{
        {"prose_4m", dglz2_test::prose_bytes(4u << 20)},
        {"json_1m", dglz2_test::repeat_to(dglz2_test::json_bytes(), 1u << 20)},
    };
    for (const Corpus& corpus : corpora) {
      for (const std::uint8_t lit_ctx_bits : {std::uint8_t{3}, std::uint8_t{8}}) {
        config.lit_ctx_bits = lit_ctx_bits;
        const ParseOptions options = parse_options_for(config);
        const std::vector<Token> tokens = parse(corpus.data, options);
        const auto size = static_cast<std::uint32_t>(corpus.data.size());
        const BlockStats stats = stats_of(tokens, size);
        BlockHeader base;
        base.version = kFormatVersion;
        base.flags = kHdrFlagWindowBlock;
        base.uncompressed_size = size;
        base.segment_shift = config.segment_shift;
        base.num_segments = num_segments(size, config.segment_shift);

        std::vector<Token> expanded;
        const bool expansion_differs = expand_short_matches(tokens, expanded);

        StreamEstimate rep_estimate;
        accumulate_estimate(tokens, corpus.data, true, config.segment_shift, config.lit_ctx_bits,
                            rep_estimate);
        StreamEstimate plain_estimate;
        accumulate_estimate(expansion_differs ? expanded : tokens, corpus.data, false,
                            config.segment_shift, config.lit_ctx_bits, plain_estimate);

        std::array<double, 4> estimated{};
        std::array<std::size_t, 4> packed{};
        std::size_t index = 0;
        for (const bool rep : {false, true}) {
            for (const bool lit_ctx : {false, true}) {
                estimated[index] = estimate_payload(rep ? rep_estimate : plain_estimate, lit_ctx,
                                                    config.lit_ctx_bits, config.lanes,
                                                    base.num_segments, config.sparse_tables);
                const bool use_expanded = !rep && expansion_differs;
                TokenStreams streams;
                REQUIRE(ok(build_streams(use_expanded ? expanded : tokens, corpus.data, config, rep,
                                         streams,
                                         use_expanded ? stats_of(expanded, size) : stats)));
                PackScratch scratch;
                std::vector<std::byte> out;
                REQUIRE(ok(pack_block(streams, base, lit_ctx, config.lit_ctx_bits, config.lanes,
                                      config.sparse_tables, nullptr, scratch, out)));
                packed[index] = out.size();
                ++index;
            }
        }
        std::size_t estimated_best = 0;
        std::size_t packed_best = 0;
        for (std::size_t variant = 1; variant < 4; ++variant) {
            if (estimated[variant] < estimated[estimated_best]) {
                estimated_best = variant;
            }
            if (packed[variant] < packed[packed_best]) {
                packed_best = variant;
            }
        }
        REQUIRE_EQ(estimated_best, packed_best);
      }
    }
}

// The cost-aware parse is an optimisation: on every corpus its packed payload
// must not be larger than the length-based one (the acceptance rule of the
// feature). Both parses are packed with the same feature variants and the best
// variant of each is compared.
TEST(cost_aware_parse_never_packs_larger) {
    using namespace digamma::codec::dglz2;
    std::vector<Corpus> corpora = dglz2_test::corpora();
    corpora.push_back({"text_256k", dglz2_test::text_bytes(256 * 1024)});
    corpora.push_back({"prose_256k", dglz2_test::prose_bytes(256 * 1024)});
    corpora.push_back({"json_256k", dglz2_test::repeat_to(dglz2_test::json_bytes(), 256 * 1024)});

    Config config;
    config.max = true;
    config.adaptive = false;
    config.rep = true;
    config.lit_ctx_bits = kV2MaxLitCtxBits;
    ParseOptions options = parse_options_for(config);

    for (const Corpus& corpus : corpora) {
        const auto size = static_cast<std::uint32_t>(corpus.data.size());
        BlockHeader base;
        base.version = kFormatVersion;
        base.flags = kHdrFlagWindowBlock;
        base.uncompressed_size = size;
        base.segment_shift = config.segment_shift;
        base.num_segments = num_segments(size, config.segment_shift);

        options.cost_mode = CostMode::kOff;
        const std::vector<Token> plain = parse(corpus.data, options);
        options.cost_mode = CostMode::kOn;
        const std::vector<Token> priced = parse(corpus.data, options);

        const auto packed_size = [&](const std::vector<Token>& tokens) {
            std::vector<Token> expanded;
            const bool differs = expand_short_matches(tokens, expanded);
            std::size_t best = static_cast<std::size_t>(-1);
            for (const bool rep : {false, true}) {
                const bool use_expanded = !rep && differs;
                const std::vector<Token>& list = use_expanded ? expanded : tokens;
                TokenStreams streams;
                REQUIRE(ok(build_streams(list, corpus.data, config, rep, streams,
                                         stats_of(list, size))));
                PackScratch scratch;
                std::vector<std::byte> out;
                REQUIRE(ok(pack_block(streams, base, config.lit_ctx_bits > 0, config.lit_ctx_bits,
                                      config.lanes, config.sparse_tables, nullptr, scratch, out)));
                best = std::min(best, out.size());
            }
            return best;
        };
        REQUIRE(packed_size(priced) <= packed_size(plain));
    }
}

// Order-1 LIT contexts: k = 4 and k = 8 against the current k = 3 block, all
// with sparse tables on. The micro gain is the mean over the corpora; the
// spread is reported as the MDE proxy (2 sigma / sqrt(n), 95%).
TEST(order1_ratio_report) {
    const std::vector<Corpus> corpora{
        {"text_256k", dglz2_test::text_bytes(256 * 1024)},
        {"json_256k", dglz2_test::repeat_to(dglz2_test::json_bytes(), 256 * 1024)},
        {"prose_256k", dglz2_test::prose_bytes(256 * 1024)},
        {"prose_1m", dglz2_test::prose_bytes(1u << 20)},
        {"mixed_200k", dglz2_test::mixed_bytes()},
        {"rep_records", dglz2_test::rep_bytes(64 * 1024)},
    };
    Config config;
    config.sparse_tables = true;
    config.adaptive = false;
    config.rep = true;
    std::vector<double> gains4;
    std::vector<double> gains8;
    std::cout << "\n[order1] corpus        k=3      k=4      k=8   gain4   gain8\n";
    for (const Corpus& corpus : corpora) {
        std::array<std::size_t, 3> sizes{};
        std::size_t index = 0;
        for (const std::uint8_t bits :
             {std::uint8_t{3}, std::uint8_t{4}, digamma::codec::dglz2::kOrder1LitCtxBits}) {
            config.lit_ctx_bits = bits;
            sizes[index++] = compress_ok(corpus.data, config).size();
        }
        gains4.push_back(gain(sizes[0], sizes[1]));
        gains8.push_back(gain(sizes[0], sizes[2]));
        // The gate: order-1 must never be worse on a corpus.
        REQUIRE(gains8.back() >= 0.0);
        std::cout << "[order1] " << std::left << std::setw(13) << corpus.name << std::right
                  << std::setw(8) << sizes[0] << std::setw(9) << sizes[1] << std::setw(9) << sizes[2]
                  << std::setw(8) << fixed(gains4.back(), 1) << "%" << std::setw(7)
                  << fixed(gains8.back(), 1) << "%\n";
    }
    const auto summarize = [](const std::vector<double>& gains) {
        double mean = 0.0;
        for (const double value : gains) {
            mean += value;
        }
        mean /= static_cast<double>(gains.size());
        double variance = 0.0;
        for (const double value : gains) {
            variance += (value - mean) * (value - mean);
        }
        variance /= static_cast<double>(gains.size() - 1);
        const double mde = 2.0 * std::sqrt(variance / static_cast<double>(gains.size()));
        return std::array<double, 2>{mean, mde};
    };
    const auto [micro4, mde4] = summarize(gains4);
    const auto [micro8, mde8] = summarize(gains8);
    std::cout << "[order1] micro gain k=4: " << fixed(micro4, 2) << "% (MDE " << fixed(mde4, 2)
              << "%), k=8: " << fixed(micro8, 2) << "% (MDE " << fixed(mde8, 2) << "%)\n";
    // Machine-readable summary for bench/perf_gate.py (MICRO profile:
    // min_gain 0.03, max_mde 0.015). Gains are fractions, not percents.
    const std::string order1_json = env_string("DIGAMMA_ORDER1_JSON");
    if (!order1_json.empty()) {
        std::ofstream file(order1_json, std::ios::binary | std::ios::trunc);
        if (!file) {
            std::cout << "[order1] cannot write " << order1_json << "\n";
        } else {
            file << std::fixed << std::setprecision(4);
            file << "{\n  \"schema\": 1,\n  \"order1\": {\n";
            file << "    \"k\": " << static_cast<int>(digamma::codec::dglz2::kOrder1LitCtxBits) << ",\n";
            file << "    \"micro_gain\": " << micro8 / 100.0 << ",\n";
            file << "    \"mde\": " << mde8 / 100.0 << ",\n";
            file << "    \"micro_gain_k4\": " << micro4 / 100.0 << ",\n";
            file << "    \"mde_k4\": " << mde4 / 100.0 << ",\n";
            file << "    \"corpora\": [";
            for (std::size_t index = 0; index < corpora.size(); ++index) {
                file << (index == 0 ? "\n" : ",\n");
                file << "      {\"name\": \"" << corpora[index].name
                     << "\", \"gain\": " << gains8[index] / 100.0 << "}";
            }
            file << "\n    ]\n  }\n}\n";
        }
    }
    // The gate: at least 3% micro gain for the recommended order-1 width, and
    // the gain must clear its own noise floor (a regression hidden under the
    // MDE still fails).
    REQUIRE(micro8 >= 3.0);
    REQUIRE(micro8 - mde8 > 0.0);
    // The 1.5% MDE budget is the decision gate, not a unit-test gate while the
    // clean measurement is above it: enable it explicitly (DIGAMMA_ORDER1_GATE=1).
    if (env_flag("DIGAMMA_ORDER1_GATE")) {
        REQUIRE(mde8 <= 1.5);
    }

    // Speed on 256 KiB of prose: compress + decompress, best of 3.
    std::cout << "[order1] speed prose_256k (compress+decompress, best of 3)\n";
    const std::vector<std::byte> speed_data = dglz2_test::prose_bytes(256 * 1024);
    const std::uint32_t speed_size = static_cast<std::uint32_t>(speed_data.size());
    for (const std::uint8_t bits : {std::uint8_t{3}, std::uint8_t{4}, std::uint8_t{8}}) {
        config.lit_ctx_bits = bits;
        double best = 1e18;
        for (int run = 0; run < 3; ++run) {
            const auto start = std::chrono::steady_clock::now();
            const std::vector<std::byte> payload = compress_ok(speed_data, config);
            const std::vector<std::byte> restored = decompress_ok(payload, speed_size, params_of(config));
            REQUIRE(restored == speed_data);
            const auto stop = std::chrono::steady_clock::now();
            best = std::min(best, std::chrono::duration<double, std::milli>(stop - start).count());
        }
        std::cout << "[order1]   k=" << static_cast<int>(bits) << ": " << fixed(best, 1) << " ms\n";
    }
}

// Sparse frequency tables (params v3): the layout must never grow a payload
// and must win at least 15% on the real text file (DIGAMMA_RATIO_CORPUS).
TEST(sparse_tables_gate) {
    const std::vector<Corpus> corpora{
        {"text_256k", dglz2_test::text_bytes(256 * 1024)},
        {"json_256k", dglz2_test::repeat_to(dglz2_test::json_bytes(), 256 * 1024)},
        {"prose_256k", dglz2_test::prose_bytes(256 * 1024)},
        {"prose_1m", dglz2_test::prose_bytes(1u << 20)},
        {"mixed_200k", dglz2_test::mixed_bytes()},
        {"rep_records", dglz2_test::rep_bytes(64 * 1024)},
        {"random_64k", dglz2_test::random_bytes(64 * 1024, 5)},
    };
    std::cout << "\n[sparse] corpus          dense   sparse     gain\n";
    for (const Corpus& corpus : corpora) {
        Config dense;
        dense.sparse_tables = false;
        Config sparse;
        const std::size_t dense_size = compress_ok(corpus.data, dense).size();
        const std::size_t sparse_size = compress_ok(corpus.data, sparse).size();
        std::cout << "[sparse] " << std::left << std::setw(14) << corpus.name << std::right
                  << std::setw(7) << dense_size << std::setw(9) << sparse_size << std::setw(8)
                  << fixed(gain(dense_size, sparse_size), 1) << "%\n";
        REQUIRE(sparse_size <= dense_size);
    }

    const std::string path = env_string("DIGAMMA_RATIO_CORPUS");
    if (!path.empty()) {
        const std::vector<std::byte> data = read_file(path);
        Config dense;
        dense.sparse_tables = false;
        Config sparse;
        const std::size_t dense_size = compress_ok(data, dense).size();
        const std::size_t sparse_size = compress_ok(data, sparse).size();
        std::cout << "\n[sparse] " << path << ": dense " << dense_size << " B, sparse "
                  << sparse_size << " B, gain " << fixed(gain(dense_size, sparse_size), 1) << "%\n";
        REQUIRE(sparse_size * 100 <= dense_size * 85);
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

    // Same measurement on a binary corpus (text followed by noise), where
    // match lengths and distances have a different shape. More rounds because
    // one decode is only a few hundred microseconds.
    const std::vector<std::byte> binary =
        dglz2_test::repeat_to(dglz2_test::mixed_bytes(), 1u << 20);
    const std::uint32_t binary_size = static_cast<std::uint32_t>(binary.size());
    const Config binary_config;
    const std::vector<std::byte> binary_payload = compress_ok(binary, binary_config);
    const auto binary_params = params_of(binary_config);
    const double binary_ms = best_ms(
        [&] {
            const auto decoded = decompress_ok(binary_payload, binary_size, binary_params);
            (void)decoded;
        },
        20);
    const double binary_mbps = static_cast<double>(binary_size) / (binary_ms * 1000.0);
    std::cout << "[speed]   " << std::left << std::setw(14) << "v2 binary auto" << std::right << ": "
              << fixed(binary_ms, 2) << " ms (" << fixed(binary_mbps, 0) << " MB/s)\n";
}

// Phase split and stream distribution on the three 1 MiB shape corpora:
// natural text (prose), structured records (json) and text followed by noise
// (mixed). Forced max preset with REP and LIT contexts so every stream and
// every model-building branch is exercised.
TEST(phase_timing_report) {
    const int runs = timing_runs();
    Config config;
    config.max = true;
    config.adaptive = false;
    config.rep = true;
    config.lit_ctx_bits = kV2MaxLitCtxBits;

    const std::vector<Corpus> corpora{
        {"prose_1m", dglz2_test::prose_bytes(1u << 20)},
        {"json_1m", dglz2_test::repeat_to(dglz2_test::json_bytes(), 1u << 20)},
        {"mixed_1m", dglz2_test::repeat_to(dglz2_test::mixed_bytes(), 1u << 20)},
    };
    const auto params = params_of(config);

    std::cout << "\n[timing] DGLZ2 phase report, median of N=" << runs
              << " (DIGAMMA_TIMING_RUNS), max preset, forced REP+LIT_CTX\n"
              << "[timing] phases are independent medians: sub-millisecond rows carry clock/cache noise\n";
    for (const Corpus& corpus : corpora) {
        const auto size = static_cast<std::uint32_t>(corpus.data.size());
        const std::vector<std::byte> payload = compress_ok(corpus.data, config);

        std::vector<double> parse_ms;
        std::vector<double> streams_ms;
        std::vector<double> tables_ms;
        std::vector<double> pack_ms;
        std::vector<double> compress_ms;
        std::vector<double> entropy_ms;
        std::vector<double> rebuild_ms;
        std::vector<double> decompress_ms;
        for (int run = 0; run < runs; ++run) {
            const auto encode = digamma::codec::dglz2::encode_phases_once(corpus.data, config);
            parse_ms.push_back(encode.parse_ms);
            streams_ms.push_back(encode.streams_ms);
            tables_ms.push_back(encode.tables_ms);
            pack_ms.push_back(encode.pack_ms);
            compress_ms.push_back(encode.total_ms);

            const auto decode = digamma::codec::dglz2::decode_phases_once(payload, size, params);
            entropy_ms.push_back(decode.entropy_ms);
            rebuild_ms.push_back(decode.rebuild_ms);
            decompress_ms.push_back(decode.total_ms);
        }

        std::cout << "[timing] " << corpus.name << " (" << corpus.data.size() << " B)\n";
        timing_row("parse", median(parse_ms), corpus.data.size());
        timing_row("build_streams", median(streams_ms), corpus.data.size());
        timing_row("tables", median(tables_ms), corpus.data.size());
        timing_row("pack", median(pack_ms), corpus.data.size());
        timing_row("compress total", median(compress_ms), corpus.data.size());
        timing_row("entropy decode", median(entropy_ms), corpus.data.size());
        timing_row("reconstruct", median(rebuild_ms), corpus.data.size());
        timing_row("decompress total", median(decompress_ms), corpus.data.size());

        stream_distribution(corpus.name, payload);
    }
}
