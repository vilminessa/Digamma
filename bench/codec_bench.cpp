// Codec micro-benchmarks: rANS decode, DGLZ2 decode/reconstruct/parse/streams/
// tables/pack, the match finder and the LZ match copy, each measured on
// deterministic inputs from tests/unit/codec/dglz2/dglz2_test_support.hpp.
//
// Release only: the file refuses to compile in a Debug configuration, and the
// CMake registration is Release-only as well (bench/CMakeLists.txt).
//
// Output: a human table on stdout. DIGAMMA_BENCH_JSON=1 prints the JSON
// document instead; any other non-empty value is a path the JSON is written
// to (the table stays on stdout). DIGAMMA_BENCH_FILTER selects cases by
// comma-separated substrings of their name, DIGAMMA_BENCH_RUNS sets the number
// of timed samples per case (median over samples).
//
// Every case verifies a digest of its output on every iteration, so the
// optimiser cannot delete the measured work (the digest of the warmup pass is
// the expected one; a mismatch aborts with exit code 2).

#if !defined(NDEBUG)
#error "digamma_codec_bench is Release-only: configure it with a Release build"
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "dglz2_test_support.hpp"

// --- Phase helpers of dglz2.cpp -------------------------------------------
//
// build_streams(), build_table(), build_lit_model() and pack_block() are
// anonymous-namespace helpers of src/codec/dglz2/dglz2.cpp: no public symbol
// exposes them. Like ratio_test.cpp, this TU includes that translation unit a
// second time with its public entry points renamed, so the helpers become
// local to this TU and the benchmark calls the very same functions the codec
// runs. The production copy stays linked and keeps the renamed-away symbols.
//
// Every header dglz2.cpp includes is pre-included first, so the rename macros
// only rewrite names inside that file's own body.
#include "byte_io.hpp"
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
// included above), so the renamed copy gets an equivalent one. The overloads of
// the renamed entry points are declared here too: dglz2.cpp calls them before
// their definitions, and the header declarations above keep the real names.
namespace digamma::codec::dglz2 {
[[nodiscard]] Status dglz2_bench_reconstruct(const TokenBlock& block, const CodecParams& params,
                                            std::vector<std::byte>& out);
[[nodiscard]] Result dglz2_bench_compress(std::span<const std::byte> data, const Config& config,
                                         Backend* entropy_backend);
[[nodiscard]] Result dglz2_bench_compress(std::span<const std::byte> data, const Config& config,
                                         Backend* entropy_backend, ParseBackend* parse_backend);
[[nodiscard]] Result dglz2_bench_decompress(std::span<const std::byte> payload,
                                           std::uint32_t expected_size, const CodecParams& params,
                                           std::uint32_t max_block_size,
                                           Backend* entropy_backend);
[[nodiscard]] Result dglz2_bench_decompress(std::span<const std::byte> payload,
                                           std::uint32_t expected_size, const Config& config,
                                           Backend* entropy_backend);
[[nodiscard]] Status dglz2_bench_decode_token_streams(std::span<const std::byte> payload,
                                                     std::uint32_t expected_size,
                                                     const CodecParams& params, TokenBlock& out,
                                                     std::uint32_t max_block_size,
                                                     Backend* entropy_backend);
[[nodiscard]] Status dglz2_bench_decompress_into(std::span<const std::byte> payload,
                                                std::span<std::byte> out,
                                                const CodecParams& params,
                                                std::uint32_t max_block_size,
                                                BlockBackend* block_backend) noexcept;
}  // namespace digamma::codec::dglz2

#define compress dglz2_bench_compress
#define compress_with_match_finder dglz2_bench_compress_with_match_finder
#define compress_into dglz2_bench_compress_into
#define decode_token_streams dglz2_bench_decode_token_streams
#define decompress dglz2_bench_decompress
#define decompress_into dglz2_bench_decompress_into
#define decompress_into_limited dglz2_bench_decompress_into_limited
#define params_of dglz2_bench_params_of
#define reconstruct dglz2_bench_reconstruct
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

// --- Small benchmark harness ----------------------------------------------

namespace {

using Clock = std::chrono::steady_clock;
using digamma::codec::ok;

constexpr std::uint64_t kFnvOffset = 1469598103934665603ull;
constexpr std::uint64_t kFnvPrime = 1099511628211ull;

// FNV-1a over a bounded sample of the data: cheap enough to stay inside the
// timed loop, strong enough that a wrong output byte changes the digest.
struct Digest {
    std::uint64_t value = kFnvOffset;

    void add(std::uint64_t item) {
        for (int shift = 0; shift < 64; shift += 8) {
            value ^= (item >> shift) & 0xFFu;
            value *= kFnvPrime;
        }
    }

    void add_bytes(std::span<const std::byte> data, std::size_t limit = 48) {
        add(data.size());
        if (data.empty()) {
            return;
        }
        const std::size_t stride = data.size() <= limit ? 1 : data.size() / limit;
        for (std::size_t index = 0; index < data.size(); index += stride) {
            value ^= std::to_integer<std::uint8_t>(data[index]);
            value *= kFnvPrime;
        }
        value ^= std::to_integer<std::uint8_t>(data.back());
        value *= kFnvPrime;
    }
};

std::uint64_t sampled_digest(std::span<const std::byte> data) {
    Digest digest;
    digest.add_bytes(data);
    return digest.value;
}

// Keeps the result of an inline, compute-only operation observable per
// iteration: without it the optimiser could keep only the last iteration's
// result (the post-run digest only reads the final state).
volatile std::uint64_t g_bench_sink = 0;

// One benchmark: `op` is the timed work, `digest` a cheap fingerprint of what
// it produced (checked against the warmup pass) and `reset` restores mutable
// state between runs so every run repeats the same operation sequence.
struct BenchCase {
    std::string name;
    std::size_t unit_bytes = 0;  // logical bytes per operation, for MB/s
    int iters = 1;
    std::function<void()> op;
    std::function<std::uint64_t()> digest;
    std::function<void()> reset;
};

struct CaseResult {
    std::string name;
    std::size_t unit_bytes = 0;
    int iters = 1;
    int runs = 0;
    std::vector<double> samples_ns;  // per-operation time of each run
    double median_ns = 0.0;
    double min_ns = 0.0;
    double p10_ns = 0.0;
    double p90_ns = 0.0;
    double mad_ns = 0.0;
    double mb_per_s = 0.0;
    std::size_t outliers = 0;
    std::uint64_t digest = 0;
};

double median_of(std::vector<double> values) {
    if (values.empty()) {
        return 0.0;
    }
    std::sort(values.begin(), values.end());
    const std::size_t count = values.size();
    if (count % 2 != 0) {
        return values[count / 2];
    }
    return 0.5 * (values[count / 2 - 1] + values[count / 2]);
}

double percentile_of(std::vector<double> values, double percent) {
    if (values.empty()) {
        return 0.0;
    }
    std::sort(values.begin(), values.end());
    if (values.size() == 1) {
        return values[0];
    }
    const double position = static_cast<double>(values.size() - 1) * percent / 100.0;
    const std::size_t low = static_cast<std::size_t>(std::floor(position));
    const std::size_t high = std::min(low + 1, values.size() - 1);
    const double fraction = position - static_cast<double>(low);
    return values[low] + (values[high] - values[low]) * fraction;
}

// Scaled MAD (1.4826 * median absolute deviation), comparable to a standard
// deviation for normal data.
double scaled_mad(const std::vector<double>& values) {
    if (values.empty()) {
        return 0.0;
    }
    const double center = median_of(values);
    std::vector<double> deviations;
    deviations.reserve(values.size());
    for (const double value : values) {
        deviations.push_back(std::abs(value - center));
    }
    return 1.4826 * median_of(deviations);
}

// MAD-based outliers are counted, never removed.
std::size_t count_outliers(const std::vector<double>& values) {
    if (values.empty()) {
        return 0;
    }
    const double center = median_of(values);
    const double sigma = scaled_mad(values);
    std::size_t count = 0;
    for (const double value : values) {
        const bool outlier = sigma == 0.0 ? value != center : std::abs(value - center) > 3.5 * sigma;
        count += outlier ? 1 : 0;
    }
    return count;
}

CaseResult run_case(const BenchCase& bench, int runs) {
    // Warmup pass: also fixes the expected digest. The digest is taken once
    // per run, after the timed block, so fingerprinting never inflates the
    // measurement; the operations themselves keep their result observable
    // (the digest reads it, and the inline cases rotate their destination).
    if (bench.reset) {
        bench.reset();
    }
    for (int index = 0; index < bench.iters; ++index) {
        bench.op();
    }
    const std::uint64_t expected = bench.digest();

    CaseResult result;
    result.name = bench.name;
    result.unit_bytes = bench.unit_bytes;
    result.iters = bench.iters;
    result.runs = runs;
    result.digest = expected;
    result.samples_ns.reserve(static_cast<std::size_t>(runs));
    for (int run = 0; run < runs; ++run) {
        if (bench.reset) {
            bench.reset();
        }
        const Clock::time_point start = Clock::now();
        for (int index = 0; index < bench.iters; ++index) {
            bench.op();
        }
        const Clock::time_point stop = Clock::now();
        if (bench.digest() != expected) {
            std::ostringstream message;
            message << "digest mismatch in case '" << bench.name << "'";
            throw std::runtime_error(message.str());
        }
        const double total_ns =
            std::chrono::duration<double, std::nano>(stop - start).count();
        result.samples_ns.push_back(total_ns / static_cast<double>(bench.iters));
    }
    const std::vector<double>& samples = result.samples_ns;
    result.median_ns = median_of(samples);
    result.min_ns = *std::min_element(samples.begin(), samples.end());
    result.p10_ns = percentile_of(samples, 10);
    result.p90_ns = percentile_of(samples, 90);
    result.mad_ns = scaled_mad(samples);
    result.outliers = count_outliers(samples);
    result.mb_per_s = result.median_ns > 0.0
                          ? static_cast<double>(result.unit_bytes) / result.median_ns * 1000.0
                          : 0.0;
    return result;
}

std::string format_hex(std::uint64_t value) {
    std::ostringstream stream;
    stream << "0x" << std::hex << std::setw(16) << std::setfill('0') << value;
    return stream.str();
}

std::string json_escape(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char character : text) {
        switch (character) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            default:
                out += character;
                break;
        }
    }
    return out;
}

void write_json(std::ostream& out, const std::vector<CaseResult>& results, const std::string& filter,
                int runs) {
    out << "{\n";
    out << "  \"schema\": 1,\n";
    out << "  \"harness\": \"digamma-codec-bench\",\n";
    out << "  \"filter\": \"" << json_escape(filter) << "\",\n";
    out << "  \"runs\": " << runs << ",\n";
    out << "  \"cases\": [\n";
    for (std::size_t index = 0; index < results.size(); ++index) {
        const CaseResult& result = results[index];
        out << "    {\n";
        out << "      \"name\": \"" << json_escape(result.name) << "\",\n";
        out << "      \"unit_bytes\": " << result.unit_bytes << ",\n";
        out << "      \"iters\": " << result.iters << ",\n";
        out << "      \"runs\": " << result.runs << ",\n";
        out << "      \"samples_ns\": [";
        for (std::size_t sample = 0; sample < result.samples_ns.size(); ++sample) {
            if (sample != 0) {
                out << ", ";
            }
            out << std::fixed << std::setprecision(6) << result.samples_ns[sample];
        }
        out << "],\n";
        out << std::fixed << std::setprecision(6);
        out << "      \"median_ns\": " << result.median_ns << ",\n";
        out << "      \"min_ns\": " << result.min_ns << ",\n";
        out << "      \"p10_ns\": " << result.p10_ns << ",\n";
        out << "      \"p90_ns\": " << result.p90_ns << ",\n";
        out << "      \"mad_ns\": " << result.mad_ns << ",\n";
        out << "      \"mb_per_s\": " << result.mb_per_s << ",\n";
        out << "      \"outliers\": " << result.outliers << ",\n";
        out << "      \"digest\": \"" << format_hex(result.digest) << "\"\n";
        out << "    }" << (index + 1 == results.size() ? "" : ",") << "\n";
    }
    out << "  ]\n";
    out << "}\n";
}

void print_table(const std::vector<CaseResult>& results, int runs, const std::string& filter) {
    std::cout << "digamma codec bench: " << results.size() << " case(s), " << runs
              << " run(s) each (median), MB = 1e6 bytes";
    if (!filter.empty()) {
        std::cout << ", filter '" << filter << "'";
    }
    std::cout << "\n\n";
    std::cout << std::left << std::setw(40) << "case" << std::right << std::setw(12) << "MB/s"
              << std::setw(14) << "median ns" << std::setw(12) << "min ns" << std::setw(8)
              << "iters" << std::setw(8) << "outl"
              << "\n";
    for (const CaseResult& result : results) {
        std::cout << std::left << std::setw(40) << result.name << std::right << std::fixed
                  << std::setprecision(2) << std::setw(12) << result.mb_per_s
                  << std::setprecision(1) << std::setw(14) << result.median_ns << std::setw(12)
                  << result.min_ns << std::setw(8) << result.iters << std::setw(8)
                  << result.outliers << "\n";
    }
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

int env_int(const char* name, int fallback, int minimum, int maximum) {
    const std::string text = env_string(name);
    if (text.empty()) {
        return fallback;
    }
    char* end = nullptr;
    const long parsed = std::strtol(text.c_str(), &end, 10);
    if (end == text.c_str() || parsed <= 0) {
        return fallback;
    }
    return static_cast<int>(std::clamp<long>(parsed, minimum, maximum));
}

std::vector<std::string> split_filter(const std::string& filter) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (start <= filter.size()) {
        std::size_t comma = filter.find(',', start);
        if (comma == std::string::npos) {
            comma = filter.size();
        }
        std::string part = filter.substr(start, comma - start);
        const std::size_t first = part.find_first_not_of(" \t");
        const std::size_t last = part.find_last_not_of(" \t");
        if (first != std::string::npos) {
            parts.push_back(part.substr(first, last - first + 1));
        }
        start = comma + 1;
    }
    return parts;
}

bool matches_filter(const std::string& name, const std::vector<std::string>& filters) {
    if (filters.empty()) {
        return true;
    }
    return std::any_of(filters.begin(), filters.end(), [&name](const std::string& filter) {
        return name.find(filter) != std::string::npos;
    });
}

// --- Case builders: rANS, LZ and the public DGLZ2 machinery ----------------

BenchCase make_rans_decode_into_case() {
    struct State {
        std::vector<std::uint32_t> state;
        std::vector<std::uint32_t> lane_len;
        std::vector<std::byte> payload;
        digamma::codec::rans::DecodeTable lut;
        digamma::codec::rans::CoderParams params;
        std::uint32_t lanes = 8;
        std::uint32_t raw_size = 0;
        std::vector<std::byte> out;
    };
    auto shared = std::make_shared<State>();
    State& state = *shared;
    const std::vector<std::byte> symbols = dglz2_test::prose_bytes(64 * 1024);
    state.raw_size = static_cast<std::uint32_t>(symbols.size());
    std::array<std::uint64_t, digamma::codec::rans::kSymbols> histogram{};
    for (const std::byte value : symbols) {
        ++histogram[std::to_integer<std::size_t>(value)];
    }
    digamma::codec::rans::FrequencyTable table;
    REQUIRE(digamma::codec::rans::normalize(histogram, symbols.size(),
                                           digamma::codec::rans::kScale,
                                           table.freq) == digamma::codec::rans::Status::kOk);
    digamma::codec::rans::build_cum(table.freq, table.cum);
    REQUIRE(digamma::codec::rans::build_lut(table, digamma::codec::rans::kScale, state.lut) ==
            digamma::codec::rans::Status::kOk);
    digamma::codec::rans::EncoderOutput encoded;
    REQUIRE(digamma::codec::rans::encode(symbols, table, state.params, state.lanes, encoded) ==
            digamma::codec::rans::Status::kOk);
    state.state = encoded.state;
    for (const std::vector<std::byte>& region : encoded.regions) {
        state.lane_len.push_back(static_cast<std::uint32_t>(region.size()));
        state.payload.insert(state.payload.end(), region.begin(), region.end());
    }
    state.out.resize(state.raw_size);
    REQUIRE(ok(digamma::codec::rans::decode_into(state.state, state.lane_len, state.payload,
                                                state.raw_size, state.raw_size, state.lut,
                                                state.params, state.lanes, state.out)));
    REQUIRE(state.out == symbols);
    return BenchCase{
        "rans.decode_into",
        state.raw_size,
        64,
        [shared] {
            REQUIRE(ok(digamma::codec::rans::decode_into(
                shared->state, shared->lane_len, shared->payload, shared->raw_size,
                shared->raw_size, shared->lut, shared->params, shared->lanes, shared->out)));
        },
        [shared] { return sampled_digest(shared->out); },
        nullptr};
}

BenchCase make_copy_match_case(std::string name, std::uint32_t distance, std::uint32_t length) {
    // ~20 ms of work per timed run; the destination regions are capped so the
    // buffer (and the between-run restore) stays small for long copies.
    const long long estimate = 20000000ll / (static_cast<long long>(length) + 64);
    const int iters = static_cast<int>(std::clamp<long long>(estimate, 1000, 500000));
    constexpr std::size_t kMaxRegions = 8192;

    struct State {
        std::vector<std::byte> buffer;
        std::vector<std::byte> initial;
        std::size_t base = 4096;
        std::size_t regions = 0;
        std::size_t cursor = 0;
    };
    auto shared = std::make_shared<State>();
    State& state = *shared;
    state.regions = std::min<std::size_t>(kMaxRegions, static_cast<std::size_t>(iters));
    // One destination region per iteration, all inside the already written
    // prefix, so every iteration is a distinct write: the post-run digest of
    // all regions forces every one of them to happen.
    const std::size_t needed = state.base + state.regions * length;
    state.buffer = dglz2_test::repeat_to(dglz2_test::prose_bytes(1u << 20),
                                        needed + (1u << 20));

    // Reference: the documented byte-by-byte periodic semantics.
    std::vector<std::byte> reference(length);
    for (std::uint32_t index = 0; index < length; ++index) {
        reference[index] = index < distance
                               ? state.buffer[state.base - distance + index]
                               : reference[index - distance];
    }
    digamma::codec::lz::copy_match(state.buffer.data() + state.base, distance, length);
    REQUIRE(std::equal(reference.begin(), reference.end(),
                       state.buffer.begin() + static_cast<std::ptrdiff_t>(state.base)));
    state.initial = state.buffer;

    return BenchCase{
        std::move(name),
        length,
        iters,
        [shared, distance, length] {
            digamma::codec::lz::copy_match(
                shared->buffer.data() + shared->base + (shared->cursor % shared->regions) * length,
                distance, length);
            ++shared->cursor;
        },
        [shared, length] {
            Digest digest;
            digest.add(length);
            for (std::size_t region = 0; region < shared->regions; ++region) {
                const std::byte* out = shared->buffer.data() + shared->base + region * length;
                digest.add(std::to_integer<std::uint8_t>(out[0]));
                digest.add(std::to_integer<std::uint8_t>(out[length - 1]));
            }
            return digest.value;
        },
        [shared] {
            shared->buffer = shared->initial;
            shared->cursor = 0;
        }};
}

std::uint64_t tokens_digest(const std::vector<digamma::codec::dglz2::Token>& tokens) {
    Digest digest;
    digest.add(tokens.size());
    const std::size_t stride = std::max<std::size_t>(1, tokens.size() / 64);
    for (std::size_t index = 0; index < tokens.size(); index += stride) {
        const digamma::codec::dglz2::Token& token = tokens[index];
        digest.add(token.position);
        digest.add(token.length);
        digest.add(token.distance);
        digest.add(static_cast<std::uint64_t>(token.rep_index + 1));
    }
    if (!tokens.empty()) {
        const digamma::codec::dglz2::Token& last = tokens.back();
        digest.add(last.position);
        digest.add(last.length);
        digest.add(last.distance);
    }
    return digest.value;
}

BenchCase make_parse_case(bool max) {
    struct State {
        std::vector<std::byte> data;
        digamma::codec::dglz2::ParseOptions options;
        std::vector<digamma::codec::dglz2::Token> tokens;
    };
    auto shared = std::make_shared<State>();
    shared->data = dglz2_test::prose_bytes(256 * 1024);
    digamma::codec::dglz2::Config config;
    config.max = max;
    shared->options = digamma::codec::dglz2::parse_options_for(config);
    shared->tokens = digamma::codec::dglz2::parse(shared->data, shared->options);
    return BenchCase{
        max ? "dglz2.parse.max" : "dglz2.parse.fast",
        shared->data.size(),
        10,
        [shared] {
            shared->tokens = digamma::codec::dglz2::parse(shared->data, shared->options);
        },
        [shared] { return tokens_digest(shared->tokens); },
        nullptr};
}

BenchCase make_find_best_case() {
    struct State {
        std::vector<std::byte> data;
        std::optional<digamma::codec::dglz2::MatchFinder> finder;
        std::uint32_t cursor = 64 * 1024;
        std::optional<digamma::codec::dglz2::Match> last;

        State() {
            data = dglz2_test::prose_bytes(256 * 1024);
            finder.emplace(data, digamma::codec::dglz2::kMaxParams);
            finder->insert_upto(128 * 1024);
        }
    };
    auto shared = std::make_shared<State>();
    constexpr std::uint32_t kFirst = 64 * 1024;
    constexpr std::uint32_t kLast = 128 * 1024;
    return BenchCase{
        "dglz2.match_finder.find_best",
        64,
        300000,
        [shared] {
            shared->last = shared->finder->find_best(shared->cursor, 64);
            shared->cursor = kFirst + (shared->cursor - kFirst + 1) % (kLast - kFirst);
        },
        [shared] {
            Digest digest;
            digest.add(shared->last.has_value() ? 1 : 0);
            digest.add(shared->last.has_value() ? shared->last->length : 0);
            digest.add(shared->last.has_value() ? shared->last->distance : 0);
            return digest.value;
        },
        [shared] {
            shared->cursor = kFirst;
            shared->last.reset();
        }};
}

BenchCase make_match_length_case() {
    struct State {
        std::vector<std::byte> data;
        std::optional<digamma::codec::dglz2::MatchFinder> finder;
        std::uint32_t cursor = 64 * 1024;
        std::uint32_t distance_index = 0;
        std::uint32_t last_length = 0;
        std::uint32_t last_distance = 0;

        State() {
            data = dglz2_test::prose_bytes(256 * 1024);
            finder.emplace(data, digamma::codec::dglz2::kMaxParams);
            finder->insert_upto(128 * 1024);
        }
    };
    auto shared = std::make_shared<State>();
    constexpr std::uint32_t kFirst = 64 * 1024;
    constexpr std::uint32_t kLast = 128 * 1024;
    constexpr std::array<std::uint32_t, 5> kDistances{1, 4, 12, 64, 512};
    return BenchCase{
        "dglz2.match_finder.match_length",
        128,
        300000,
        [shared] {
            const std::uint32_t distance =
                kDistances[shared->distance_index % kDistances.size()];
            shared->last_distance = distance;
            shared->last_length =
                shared->finder->match_length(shared->cursor - distance, shared->cursor, 128, 0);
            shared->distance_index = (shared->distance_index + 1) % kDistances.size();
            shared->cursor = kFirst + (shared->cursor - kFirst + 1) % (kLast - kFirst);
        },
        [shared] {
            Digest digest;
            digest.add(shared->last_length);
            digest.add(shared->last_distance);
            return digest.value;
        },
        [shared] {
            shared->cursor = kFirst;
            shared->distance_index = 0;
        }};
}

// --- Case builders that need dglz2.cpp's anonymous-namespace helpers -------

}  // namespace

namespace digamma::codec::dglz2 {

namespace {

std::uint64_t streams_digest(const TokenStreams& streams) {
    Digest digest;
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        digest.add(streams.data[index].size());
        digest.add_bytes(streams.data[index], 16);
    }
    return digest.value;
}

std::uint64_t table_digest(const rans::FrequencyTable& table) {
    Digest digest;
    for (std::size_t index = 0; index < rans::kSymbols; index += 8) {
        digest.add(table.freq[index]);
        digest.add(table.cum[index]);
    }
    return digest.value;
}

std::uint64_t lit_model_digest(const LitModel& model) {
    Digest digest;
    digest.add(model.ctx_bits);
    for (const std::uint8_t byte : model.presence) {
        digest.add(byte);
    }
    // Only contexts that hold a table, and never past the vectors: the compact
    // path (ctx_bits >= 4) keeps no full decode LUT.
    for (std::size_t context = 0; context < model.tables.size(); ++context) {
        if (!model.has_table(context)) {
            continue;
        }
        digest.add(context);
        for (std::size_t symbol = 0; symbol < rans::kSymbols; symbol += 16) {
            digest.add(model.tables[context].freq[symbol]);
            digest.add(model.tables[context].cum[symbol]);
        }
        if (context >= model.luts.size()) {
            continue;
        }
        digest.add(model.luts[context].entries.size());
        for (std::size_t slot = 0; slot < model.luts[context].entries.size(); slot += 64) {
            digest.add(model.luts[context].entries[slot]);
        }
    }
    return digest.value;
}

std::uint64_t token_block_digest(const TokenBlock& block) {
    Digest digest;
    digest.add(block.header.uncompressed_size);
    digest.add(block.header.stream_mask);
    digest.add(block.header.num_segments);
    return digest.value ^ streams_digest(block.streams);
}

}  // namespace

void add_codec_bench_cases(std::vector<BenchCase>& cases) {
    const auto data = std::make_shared<std::vector<std::byte>>(dglz2_test::prose_bytes(256 * 1024));
    const auto size = static_cast<std::uint32_t>(data->size());
    const Config config;
    const ParseOptions options = parse_options_for(config);
    const auto tokens = std::make_shared<std::vector<Token>>(parse(*data, options));

    // build_streams: token distribution over the eight streams.
    {
        auto streams = std::make_shared<TokenStreams>();
        cases.push_back(BenchCase{
            "dglz2.build_streams",
            data->size(),
            256,
            [data, tokens, streams, config, size] {
                REQUIRE(ok(build_streams(*tokens, *data, config, true, *streams,
                                         stats_of(*tokens, size))));
                g_bench_sink = g_bench_sink ^ streams->data[0].size();
            },
            [streams] { return streams_digest(*streams); },
            nullptr});
    }

    // One fully built stream set for the table/model/pack cases.
    auto streams = std::make_shared<TokenStreams>();
    REQUIRE(ok(build_streams(*tokens, *data, config, true, *streams, stats_of(*tokens, size))));

    {
        auto table = std::make_shared<rans::FrequencyTable>();
        cases.push_back(BenchCase{
            "dglz2.build_table",
            streams->data[2].size(),
            5000,
            [streams, table] {
                REQUIRE(ok(build_table(streams->data[2], *table)));
                g_bench_sink = g_bench_sink ^ table->freq[0];
            },
            [table] { return table_digest(*table); },
            nullptr});
    }

    {
        auto model = std::make_shared<LitModel>();
        cases.push_back(BenchCase{
            "dglz2.build_lit_model",
            streams->data[0].size(),
            2000,
            [streams, model, config] {
                REQUIRE(ok(build_lit_model(*streams, 3, config.sparse_tables, *model)));
                for (const std::uint8_t byte : model->presence) {
                    g_bench_sink = g_bench_sink ^ byte;
                }
            },
            [model] { return lit_model_digest(*model); },
            nullptr});
    }

    {
        BlockHeader base;
        base.version = kFormatVersion;
        base.flags = kHdrFlagWindowBlock;
        base.uncompressed_size = size;
        base.segment_shift = config.segment_shift;
        base.num_segments = num_segments(size, config.segment_shift);
        auto packed = std::make_shared<std::vector<std::byte>>();
        auto pack_scratch = std::make_shared<PackScratch>();
        cases.push_back(BenchCase{
            "dglz2.pack_block",
            data->size(),
            128,
            [streams, base, packed, config, pack_scratch] {
                REQUIRE(ok(pack_block(*streams, base, true, 3, config.lanes, config.sparse_tables,
                                      nullptr, *pack_scratch, *packed)));
                g_bench_sink = g_bench_sink ^ packed->size();
            },
            [packed] { return sampled_digest(*packed); },
            nullptr});
    }

    // decode_lit: context-modelled LIT entropy decode.
    {
        const std::vector<std::byte> literals = dglz2_test::prose_bytes(64 * 1024);
        constexpr std::uint8_t kCtxBits = 3;
        const std::size_t context_count = std::size_t{1} << kCtxBits;
        auto model = std::make_shared<LitModel>();
        model->ctx_bits = kCtxBits;
        model->tables.resize(context_count);
        model->luts.resize(context_count);
        // Histograms and encoder models live on the heap: kMaxContexts is 256
        // now, so the stacked arrays would be 512 KiB and 1.2 MiB.
        std::vector<std::array<std::uint64_t, rans::kSymbols>> histogram(context_count);
        std::vector<std::uint64_t> totals(context_count, 0);
        std::uint8_t previous = 0;
        for (const std::byte value : literals) {
            const std::uint8_t context = static_cast<std::uint8_t>(previous >> (8 - kCtxBits));
            ++histogram[context][std::to_integer<std::size_t>(value)];
            ++totals[context];
            previous = std::to_integer<std::uint8_t>(value);
        }
        const rans::CoderParams rans_params;
        std::vector<rans::EncodeModel> encode_models(context_count);
        for (std::size_t context = 0; context < context_count; ++context) {
            if (totals[context] == 0) {
                continue;
            }
            model->presence[context / 8] = static_cast<std::uint8_t>(
                model->presence[context / 8] | (1u << (context % 8)));
            REQUIRE(rans::normalize(histogram[context], totals[context], rans::kScale,
                                    model->tables[context].freq) == rans::Status::kOk);
            rans::build_cum(model->tables[context].freq, model->tables[context].cum);
            REQUIRE(rans::build_lut(model->tables[context], rans::kScale,
                                    model->luts[context]) == rans::Status::kOk);
            REQUIRE(rans::build_encode_model(model->tables[context], rans_params,
                                             encode_models[context]) == rans::Status::kOk);
        }
        rans::EncoderOutput encoded;
        REQUIRE(ok(encode_lit(literals, *model, encode_models, rans_params,
                              rans::kDefaultLanes, encoded)));
        auto state = std::make_shared<std::vector<std::uint32_t>>(encoded.state);
        auto lane_len = std::make_shared<std::vector<std::uint32_t>>();
        auto payload = std::make_shared<std::vector<std::byte>>();
        for (const std::vector<std::byte>& region : encoded.regions) {
            lane_len->push_back(static_cast<std::uint32_t>(region.size()));
            payload->insert(payload->end(), region.begin(), region.end());
        }
        auto out = std::make_shared<std::vector<std::byte>>();
        const auto raw_size = static_cast<std::uint32_t>(literals.size());
        REQUIRE(ok(decode_lit(*state, *lane_len, *payload, raw_size, raw_size, *model,
                              rans_params, rans::kDefaultLanes, *out)));
        REQUIRE(*out == literals);
        cases.push_back(BenchCase{
            "dglz2.decode_lit",
            literals.size(),
            48,
            [state, lane_len, payload, model, out, raw_size, rans_params] {
                REQUIRE(ok(decode_lit(*state, *lane_len, *payload, raw_size, raw_size, *model,
                                      rans_params, rans::kDefaultLanes, *out)));
            },
            [out] { return sampled_digest(*out); },
            nullptr});
    }

    const Result compressed = compress(*data, config);
    REQUIRE(compressed.ok());
    const std::vector<std::byte> payload = compressed.bytes;
    const CodecParams params = params_of(config);
    {
        auto block = std::make_shared<TokenBlock>();
        REQUIRE(ok(decode_token_streams(payload, size, params, *block)));
        cases.push_back(BenchCase{
            "dglz2.decode_token_streams",
            data->size(),
            256,
            [payload, size, params, block] {
                REQUIRE(ok(decode_token_streams(payload, size, params, *block)));
            },
            [block] { return token_block_digest(*block); },
            nullptr});
    }

    {
        auto block = std::make_shared<TokenBlock>();
        REQUIRE(ok(decode_token_streams(payload, size, params, *block)));
        auto out = std::make_shared<std::vector<std::byte>>();
        REQUIRE(ok(reconstruct(*block, params, *out)));
        REQUIRE(*out == *data);
        cases.push_back(BenchCase{
            "dglz2.reconstruct",
            data->size(),
            512,
            [block, params, out] { REQUIRE(ok(reconstruct(*block, params, *out))); },
            [out] { return sampled_digest(*out); },
            nullptr});
    }
}

}  // namespace digamma::codec::dglz2

namespace {

void add_cases(std::vector<BenchCase>& cases) {
    cases.push_back(make_rans_decode_into_case());

    struct DistanceClass {
        const char* label;
        std::uint32_t distance;
    };
    constexpr std::array<DistanceClass, 5> kDistanceClasses{
        DistanceClass{"d1", 1},      DistanceClass{"d2_7", 4},
        DistanceClass{"d8_15", 12},   DistanceClass{"d16_127", 64},
        DistanceClass{"dge128", 512}};
    constexpr std::array<std::uint32_t, 4> kLengths{4, 16, 64, 256};
    for (const DistanceClass& distance : kDistanceClasses) {
        for (const std::uint32_t length : kLengths) {
            cases.push_back(make_copy_match_case(
                "lz.copy_match." + std::string(distance.label) + ".len" + std::to_string(length),
                distance.distance, length));
        }
    }

    cases.push_back(make_parse_case(false));
    cases.push_back(make_parse_case(true));
    cases.push_back(make_find_best_case());
    cases.push_back(make_match_length_case());
    digamma::codec::dglz2::add_codec_bench_cases(cases);
}

}  // namespace

int main() {
    try {
        const int runs = env_int("DIGAMMA_BENCH_RUNS", 7, 1, 1000);
        const std::string filter = env_string("DIGAMMA_BENCH_FILTER");
        const std::vector<std::string> filters = split_filter(filter);

        std::vector<BenchCase> cases;
        add_cases(cases);

        std::vector<CaseResult> results;
        for (const BenchCase& bench : cases) {
            if (!matches_filter(bench.name, filters)) {
                continue;
            }
            results.push_back(run_case(bench, runs));
        }
        if (results.empty()) {
            std::cerr << "digamma_codec_bench: no case matches filter '" << filter << "'\n";
            return 1;
        }

        const std::string json_target = env_string("DIGAMMA_BENCH_JSON");
        if (json_target == "1" || json_target == "true") {
            write_json(std::cout, results, filter, runs);
        } else {
            print_table(results, runs, filter);
            if (!json_target.empty()) {
                std::ofstream file(json_target, std::ios::binary | std::ios::trunc);
                if (!file) {
                    std::cerr << "digamma_codec_bench: cannot open '" << json_target << "'\n";
                    return 1;
                }
                write_json(file, results, filter, runs);
            }
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "digamma_codec_bench: " << error.what() << "\n";
        return 2;
    }
}
