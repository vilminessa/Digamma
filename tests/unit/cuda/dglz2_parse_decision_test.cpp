// Token-level and payload-level parity of the DGLZ2 decision kernel (the
// two-stage GPU parser) with the CPU reference, plus the batch call, the
// kDeclined fallback and a kernel-only throughput report.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <vector>

#include "cuda_test_util.hpp"
#include "dglz2_test_support.hpp"
#include "digamma/codec/dglz2/backend.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"
#include "digamma/codec/detail/dglz2/match_finder.hpp"
#include "digamma/codec/detail/dglz2/parser.hpp"
#include "digamma/cuda/dglz2_backend.hpp"
#include "digamma/cuda/lz_parse.hpp"
#include "test.hpp"
#include "token_arena.hpp"

namespace {

using digamma::codec::dglz2::Config;
using digamma::codec::dglz2::kFastParams;
using digamma::codec::dglz2::kMaxParams;
using digamma::codec::dglz2::MatchFinderParams;
using digamma::codec::dglz2::ParseOptions;
using digamma::codec::dglz2::Status;
using digamma::codec::dglz2::Token;

bool require_gpu(const char* name) {
    return digamma::cuda::test::require_device(name);
}

// The oracle's matrix: fast/max, rep on/off, search_all_reps on/off, three
// windows.
std::vector<ParseOptions> option_matrix() {
    std::vector<ParseOptions> out;
    for (const bool max : {false, true}) {
        const MatchFinderParams finder = max ? kMaxParams : kFastParams;
        for (const bool rep : {false, true}) {
            for (const bool search_all : {false, true}) {
                for (const std::uint32_t window : {64u << 10, 1u << 20, 1u << 24}) {
                    ParseOptions options;
                    options.match_finder = finder;
                    options.max_window = window;
                    options.rep = rep;
                    options.search_all_reps = search_all;
                    out.push_back(options);
                }
            }
        }
    }
    return out;
}

// The oracle's sizes, capped at 64 KiB: the naive match comparisons of the
// match finder make larger periodic corpora quadratic, the same reason the
// find_best parity test uses this cap.
std::vector<std::size_t> sizes_for(std::size_t corpus_size) {
    std::vector<std::size_t> sizes;
    for (const std::size_t size : {std::size_t{1}, std::size_t{5}, std::size_t{15},
                                  std::size_t{16 * 1024}, std::size_t{64 * 1024},
                                  std::size_t{256 * 1024}}) {
        sizes.push_back(std::min(size, corpus_size));
    }
    for (std::size_t& size : sizes) {
        size = std::min(size, std::size_t{64 * 1024});
    }
    std::sort(sizes.begin(), sizes.end());
    sizes.erase(std::unique(sizes.begin(), sizes.end()), sizes.end());
    return sizes;
}

digamma::cuda::ParseParams to_params(const ParseOptions& options, std::size_t size) {
    digamma::cuda::ParseParams params;
    params.hash_bits = digamma::codec::dglz2::hash_bits_for_size(size);
    params.max_chain = options.match_finder.max_chain;
    params.nice_len = options.match_finder.nice_len;
    params.lazy = options.match_finder.lazy;
    params.max_window = options.max_window;
    params.max_match = options.max_match;
    params.rep = options.rep;
    params.search_all_reps = options.search_all_reps;
    return params;
}

// Adversarial shapes: degenerate hash buckets, periodicity, a 5-gram repeated
// deeper than any max_chain, no matches, a tail shorter than the 5-byte hash.
std::vector<std::vector<std::byte>> adversarial_inputs() {
    std::vector<std::vector<std::byte>> out;
    out.push_back(std::vector<std::byte>(20000, std::byte{0}));  // all zeros
    for (int period = 1; period <= 5; ++period) {
        std::vector<std::byte> data;
        for (std::size_t index = 0; index < 20000; ++index) {
            data.push_back(static_cast<std::byte>(index % static_cast<std::size_t>(period)));
        }
        out.push_back(std::move(data));
    }
    {  // one 5-gram repeated deeper than any max_chain
        std::vector<std::byte> data;
        const std::array<std::byte, 5> gram{std::byte{'a'}, std::byte{'b'}, std::byte{'c'},
                                           std::byte{'d'}, std::byte{'e'}};
        for (int repeat = 0; repeat < 4000; ++repeat) {
            data.insert(data.end(), gram.begin(), gram.end());
        }
        out.push_back(std::move(data));
    }
    out.push_back(dglz2_test::random_bytes(4096, 3));           // no matches
    out.push_back({std::byte{1}, std::byte{2}, std::byte{3}});  // tail < 5 bytes
    return out;
}

void require_same_tokens(const std::vector<digamma::cuda::ParseToken>& gpu,
                         const std::vector<Token>& expected, const char* label,
                         std::size_t size, const ParseOptions& options) {
    if (gpu.size() != expected.size()) {
        std::printf("[ DBG ] %s size=%zu chain=%u lazy=%u rep=%d all=%d win=%u: %zu tokens, "
                    "CPU has %zu\n",
                    label, size, options.match_finder.max_chain, options.match_finder.lazy,
                    options.rep ? 1 : 0, options.search_all_reps ? 1 : 0, options.max_window,
                    gpu.size(), expected.size());
    }
    REQUIRE_EQ(gpu.size(), expected.size());
    for (std::size_t index = 0; index < expected.size(); ++index) {
        const Token& cpu = expected[index];
        const digamma::cuda::ParseToken& token = gpu[index];
        const bool same = token.kind == static_cast<std::uint32_t>(cpu.kind) &&
                          token.position == cpu.position && token.length == cpu.length &&
                          token.distance == cpu.distance && token.rep_index == cpu.rep_index;
        if (!same) {
            std::printf("[ DBG ] %s size=%zu chain=%u lazy=%u rep=%d all=%d win=%u token %zu: "
                        "GPU (%u,%u,%u,%u,%d) CPU (%u,%u,%u,%u,%d)\n",
                        label, size, options.match_finder.max_chain, options.match_finder.lazy,
                        options.rep ? 1 : 0, options.search_all_reps ? 1 : 0, options.max_window,
                        index, token.kind, token.position, token.length, token.distance,
                        token.rep_index, static_cast<unsigned>(cpu.kind), cpu.position,
                        cpu.length, cpu.distance, cpu.rep_index);
        }
        REQUIRE(same);
    }
}

std::uint32_t size32(std::span<const std::byte> data) {
    return static_cast<std::uint32_t>(data.size());
}

// Many short matches: a repeated 5-byte gram followed by a pseudo-random
// separator byte forces short matches every few bytes - well above the initial
// size/4 + 16 token guess. The pseudo-random separators keep long runs from
// becoming one giant match.
std::vector<std::byte> dense_match_bytes(std::size_t count) {
    const char gram[] = {'a', 'b', 'c', 'd', 'e'};
    std::vector<std::byte> out;
    out.reserve(count);
    std::uint32_t state = 0x9E3779B9u;
    const auto next_separator = [&state]() {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return static_cast<std::byte>(state >> 24);
    };
    while (out.size() < count) {
        for (const char character : gram) {
            if (out.size() == count) {
                break;
            }
            out.push_back(static_cast<std::byte>(character));
        }
        if (out.size() == count) {
            break;
        }
        out.push_back(next_separator());
    }
    return out;
}

}  // namespace

TEST(cuda_dglz2_decide_matches_cpu) {
    if (!require_gpu(__func__)) {
        return;
    }
    auto stream = digamma::cuda::Stream::create();
    REQUIRE(stream.ok());

    // The CPU reference backend of the seam answers the same sequence as the
    // direct parser (checked once, it is the plain CPU parse).
    {
        auto cpu_backend = digamma::codec::dglz2::make_cpu_parse_backend();
        REQUIRE(cpu_backend != nullptr);
        const std::vector<std::byte> data = dglz2_test::text_bytes(5000);
        const ParseOptions options;
        digamma::codec::dglz2::ParseJob job;
        job.data = data;
        job.options = options;
        std::vector<Token> tokens;
        const auto outcome = cpu_backend->parse(job, tokens);
        REQUIRE_EQ(outcome.error, digamma::codec::dglz2::BackendError::kOk);
        REQUIRE(tokens.size() == digamma::codec::dglz2::parse(data, options).size());
    }

    std::uint64_t cases = 0;
    for (const dglz2_test::Corpus& corpus : dglz2_test::corpora()) {
        for (const std::size_t size : sizes_for(corpus.data.size())) {
            const std::span<const std::byte> data(corpus.data.data(), size);
            for (const ParseOptions& options : option_matrix()) {
                const std::vector<Token> expected = digamma::codec::dglz2::parse(data, options);
                const digamma::cuda::ParseBlock block{data, to_params(options, data.size())};
                auto actual = digamma::cuda::lz_decide_blocks(
                    std::span<const digamma::cuda::ParseBlock>(&block, 1), stream.value());
                if (!actual.ok()) {
                    std::printf("[ DBG ] %s size=%zu chain=%u -> error %d\n",
                                corpus.name.c_str(), size, options.match_finder.max_chain,
                                static_cast<int>(actual.error()));
                }
                REQUIRE(actual.ok());
                require_same_tokens(actual.value()[0], expected, corpus.name.c_str(), size,
                                    options);
                ++cases;
            }
        }
    }
    std::printf("[ INFO ] DGLZ2 decision parity: %llu case(s)\n",
                static_cast<unsigned long long>(cases));
}

TEST(cuda_dglz2_decide_adversarial) {
    if (!require_gpu(__func__)) {
        return;
    }
    auto stream = digamma::cuda::Stream::create();
    REQUIRE(stream.ok());

    std::vector<ParseOptions> options_list;
    {
        ParseOptions options;  // fast, 64 KiB window: smaller than most blocks
        options.max_window = 64u << 10;
        options_list.push_back(options);
        options.max_window = 1u << 24;
        options_list.push_back(options);
        options.rep = false;
        options_list.push_back(options);
        options.match_finder = kMaxParams;
        options.rep = true;
        options.search_all_reps = true;
        options_list.push_back(options);
    }

    std::uint64_t cases = 0;
    for (const std::vector<std::byte>& data : adversarial_inputs()) {
        for (const ParseOptions& options : options_list) {
            const std::vector<Token> expected = digamma::codec::dglz2::parse(data, options);
            const digamma::cuda::ParseBlock block{data, to_params(options, data.size())};
            auto actual = digamma::cuda::lz_decide_blocks(
                std::span<const digamma::cuda::ParseBlock>(&block, 1), stream.value());
            REQUIRE(actual.ok());
            require_same_tokens(actual.value()[0], expected, "adversarial", data.size(),
                                options);
            ++cases;
        }
    }
    std::printf("[ INFO ] DGLZ2 decision adversarial: %llu case(s)\n",
                static_cast<unsigned long long>(cases));
}

TEST(cuda_dglz2_decide_batches_blocks) {
    if (!require_gpu(__func__)) {
        return;
    }
    auto stream = digamma::cuda::Stream::create();
    REQUIRE(stream.ok());

    // Independent blocks with different parameters in one call: the kernel is
    // one thread per block, so a batch must not change any block's tokens.
    const std::vector<dglz2_test::Corpus> corpora = dglz2_test::corpora();
    std::vector<std::span<const std::byte>> datas;
    std::vector<ParseOptions> options;
    for (const std::size_t index : {std::size_t{0}, std::size_t{1}, std::size_t{2},
                                    std::size_t{3}, std::size_t{6}}) {
        const dglz2_test::Corpus& corpus = corpora[index];
        const std::size_t size = std::min<std::size_t>(corpus.data.size(), 32 * 1024);
        datas.emplace_back(corpus.data.data(), size);
        ParseOptions item;
        item.match_finder = index % 2 == 0 ? kFastParams : kMaxParams;
        item.rep = index % 3 != 0;
        item.search_all_reps = index % 2 == 1;
        item.max_window = index % 2 == 0 ? (64u << 10) : (1u << 24);
        options.push_back(item);
    }

    std::vector<digamma::cuda::ParseBlock> blocks;
    std::vector<std::vector<Token>> expected;
    for (std::size_t index = 0; index < datas.size(); ++index) {
        blocks.push_back(
            digamma::cuda::ParseBlock{datas[index], to_params(options[index], datas[index].size())});
        expected.push_back(digamma::codec::dglz2::parse(datas[index], options[index]));
    }
    auto actual = digamma::cuda::lz_decide_blocks(blocks, stream.value());
    REQUIRE(actual.ok());
    REQUIRE_EQ(actual.value().size(), expected.size());
    for (std::size_t index = 0; index < expected.size(); ++index) {
        require_same_tokens(actual.value()[index], expected[index], "batch", datas[index].size(),
                            options[index]);
    }
}

TEST(cuda_dglz2_decide_token_arena_peak) {
    if (!require_gpu(__func__)) {
        return;
    }
    auto stream = digamma::cuda::Stream::create();
    REQUIRE(stream.ok());

    // Text compresses into long matches: the initial guess is enough, so the
    // single wave allocates a token arena far below the size + 2 worst case.
    const std::vector<std::byte> data = dglz2_test::text_bytes(256 * 1024);
    const ParseOptions options;
    const digamma::cuda::ParseBlock block{data, to_params(options, data.size())};
    digamma::cuda::detail::reset_token_arena_stats();
    auto decided = digamma::cuda::lz_decide_blocks(
        std::span<const digamma::cuda::ParseBlock>(&block, 1), stream.value());
    REQUIRE(decided.ok());

    const std::uint32_t initial = digamma::cuda::detail::initial_token_capacity(data.size());
    const std::size_t initial_bytes = digamma::cuda::detail::token_arena_bytes(initial);
    const std::size_t worst_case = digamma::cuda::detail::token_arena_bytes(
        digamma::cuda::detail::max_token_capacity(data.size()));
    const auto& stats = digamma::cuda::detail::token_arena_stats();
    REQUIRE_EQ(stats.allocations.load(), std::uint64_t{1});
    REQUIRE_EQ(stats.peak_token_bytes.load(), initial_bytes);
    REQUIRE(stats.peak_token_bytes.load() < worst_case);
    REQUIRE(stats.peak_arena_bytes.load() < worst_case);
    REQUIRE(stats.peak_arena_bytes.load() <=
            digamma::cuda::detail::parse_peak_estimate(
                data.size(), digamma::codec::dglz2::hash_bits_for_size(data.size())));
    std::printf("[ INFO ] 256 KiB text: token arena peak %zu bytes, worst case %zu bytes\n",
                stats.peak_token_bytes.load(), worst_case);

    // A dense block that overflows the initial guess: the recorded total
    // device buffer must still fit the worst-case estimate used for budgets.
    const std::vector<std::byte> dense = dense_match_bytes(64 * 1024);
    const digamma::cuda::ParseBlock dense_block{dense, to_params(options, dense.size())};
    digamma::cuda::detail::reset_token_arena_stats();
    auto dense_decided = digamma::cuda::lz_decide_blocks(
        std::span<const digamma::cuda::ParseBlock>(&dense_block, 1), stream.value());
    REQUIRE(dense_decided.ok());
    const auto& dense_stats = digamma::cuda::detail::token_arena_stats();
    REQUIRE(dense_stats.allocations.load() >= 2);
    REQUIRE(dense_stats.peak_arena_bytes.load() <=
            digamma::cuda::detail::parse_peak_estimate(
                dense.size(), digamma::codec::dglz2::hash_bits_for_size(dense.size())));
}

TEST(cuda_dglz2_decide_batch_with_growth_matches_cpu) {
    if (!require_gpu(__func__)) {
        return;
    }
    auto stream = digamma::cuda::Stream::create();
    REQUIRE(stream.ok());

    std::vector<std::vector<std::byte>> datas;
    datas.push_back(dense_match_bytes(64 * 1024));  // needs arena growth
    datas.push_back(dglz2_test::text_bytes(32 * 1024));
    datas.push_back(dglz2_test::random_bytes(32 * 1024, 5));

    std::vector<ParseOptions> options_list;
    {
        ParseOptions options;
        options_list.push_back(options);
    }
    {
        ParseOptions options;
        options.match_finder = kMaxParams;
        options.search_all_reps = true;  // cost-aware path
        options_list.push_back(options);
    }
    {
        ParseOptions options;
        options.rep = false;
        options_list.push_back(options);
    }

    std::vector<digamma::cuda::ParseBlock> blocks;
    std::vector<std::vector<Token>> expected;
    for (std::size_t index = 0; index < datas.size(); ++index) {
        const std::span<const std::byte> data(datas[index].data(), datas[index].size());
        blocks.push_back(digamma::cuda::ParseBlock{data, to_params(options_list[index], data.size())});
        expected.push_back(digamma::codec::dglz2::parse(data, options_list[index]));
    }
    auto actual = digamma::cuda::lz_decide_blocks(blocks, stream.value());
    REQUIRE(actual.ok());
    REQUIRE_EQ(actual.value().size(), expected.size());
    for (std::size_t index = 0; index < expected.size(); ++index) {
        require_same_tokens(actual.value()[index], expected[index], "batch growth",
                            datas[index].size(), options_list[index]);
    }
}

TEST(cuda_dglz2_parse_backend_payloads_match_cpu) {
    if (!require_gpu(__func__)) {
        return;
    }
    auto parse_backend = digamma::cuda::make_cuda_parse_backend();
    REQUIRE(parse_backend != nullptr);

    std::vector<Config> configs;
    configs.push_back(Config{});
    {
        Config config;
        config.max = true;  // lazy2 + all four reps
        configs.push_back(config);
    }
    {
        Config config;
        config.rep = false;
        configs.push_back(config);
    }
    {
        Config config;
        config.adaptive = false;
        config.lit_ctx_bits = 0;
        configs.push_back(config);
    }
    {
        Config config;
        config.max = true;
        config.max_window = 64u << 10;
        configs.push_back(config);
    }

    std::uint64_t cases = 0;
    for (const dglz2_test::Corpus& corpus : dglz2_test::corpora()) {
        if (corpus.data.size() > (256u << 10)) {
            continue;  // the 4 MiB corpus is for throughput, not for every config
        }
        for (const Config& config : configs) {
            // The max configs are cost-aware and the backend accepts them now
            // (the priced decide kernel reproduces the greedy pass): the payload
            // must be the CPU one whether the backend accelerated the parse or
            // fell back to the CPU parser.
            const auto cpu = digamma::codec::dglz2::compress(corpus.data, config);
            REQUIRE_EQ(cpu.status, Status::kOk);
            const auto gpu = digamma::codec::dglz2::compress(corpus.data, config, nullptr,
                                                            parse_backend.get());
            REQUIRE_EQ(gpu.status, Status::kOk);
            // The whole payload is byte-identical: the decision kernel produced
            // the CPU token sequence, so every later stage sees the same input.
            REQUIRE(gpu.bytes == cpu.bytes);
            ++cases;
        }
    }
    const digamma::codec::dglz2::ParseMetrics metrics = parse_backend->take_metrics();
    REQUIRE(metrics.calls > 0);
    REQUIRE(metrics.accelerated_calls > 0);
    // Every config here is reproducible by the kernel (CostMode::kAuto, no DP):
    // nothing is declined and the payload parity above is the GPU's own.
    REQUIRE_EQ(metrics.calls, metrics.accelerated_calls);
    std::printf("[ INFO ] DGLZ2 parse backend payload parity: %llu case(s), %llu call(s), "
                "%llu accelerated\n",
                static_cast<unsigned long long>(cases),
                static_cast<unsigned long long>(metrics.calls),
                static_cast<unsigned long long>(metrics.accelerated_calls));
}

TEST(cuda_dglz2_parse_backend_zero_budget_falls_back) {
    if (!require_gpu(__func__)) {
        return;
    }
    // Zero is "no VRAM": the backend declines, the codec parses on the CPU and
    // the payload stays the CPU one.
    auto parse_backend = digamma::cuda::make_cuda_parse_backend(0);
    REQUIRE(parse_backend != nullptr);
    const std::vector<std::byte> data = dglz2_test::text_bytes(5000);
    const Config config;
    const auto cpu = digamma::codec::dglz2::compress(data, config);
    REQUIRE_EQ(cpu.status, Status::kOk);
    const auto gpu = digamma::codec::dglz2::compress(data, config, nullptr, parse_backend.get());
    REQUIRE_EQ(gpu.status, Status::kOk);
    REQUIRE(gpu.bytes == cpu.bytes);
    const digamma::codec::dglz2::ParseMetrics metrics = parse_backend->take_metrics();
    REQUIRE(metrics.calls > 0);
    REQUIRE_EQ(metrics.accelerated_calls, std::uint64_t{0});
}

TEST(cuda_dglz2_parse_backend_budget_covers_worst_case_arena) {
    if (!require_gpu(__func__)) {
        return;
    }
    // A block whose parse needs the arena to grow: a budget above the
    // initial-arena estimate but below the size + 2 worst case must decline
    // instead of exceeding the user's allowed VRAM.
    const std::vector<std::byte> data = dense_match_bytes(64 * 1024);
    const std::uint32_t hash_bits = digamma::codec::dglz2::hash_bits_for_size(data.size());
    const std::uint64_t buckets = std::uint64_t{1} << hash_bits;
    const std::uint64_t initial_estimate =
        std::max(17 * std::uint64_t{data.size()} + 12 * buckets,
                  13 * std::uint64_t{data.size()} +
                      digamma::cuda::detail::token_arena_bytes(
                          digamma::cuda::detail::initial_token_capacity(data.size()))) +
        65536;
    const std::uint64_t worst_estimate =
        digamma::cuda::detail::parse_peak_estimate(data.size(), hash_bits);
    REQUIRE(initial_estimate < worst_estimate);
    const std::uint64_t middle =
        initial_estimate + (worst_estimate - initial_estimate) / 2;
    REQUIRE(middle < worst_estimate);

    const Config config;
    const auto cpu = digamma::codec::dglz2::compress(data, config);
    REQUIRE_EQ(cpu.status, Status::kOk);

    auto declined_backend = digamma::cuda::make_cuda_parse_backend(middle);
    REQUIRE(declined_backend != nullptr);
    const auto declined =
        digamma::codec::dglz2::compress(data, config, nullptr, declined_backend.get());
    REQUIRE_EQ(declined.status, Status::kOk);
    REQUIRE(declined.bytes == cpu.bytes);
    const auto declined_metrics = declined_backend->take_metrics();
    REQUIRE(declined_metrics.calls > 0);
    REQUIRE_EQ(declined_metrics.accelerated_calls, std::uint64_t{0});

    // Exactly the worst-case estimate is admitted and reproduces the CPU
    // payload (including the arena growth).
    auto allowed_backend = digamma::cuda::make_cuda_parse_backend(worst_estimate);
    REQUIRE(allowed_backend != nullptr);
    const auto allowed =
        digamma::codec::dglz2::compress(data, config, nullptr, allowed_backend.get());
    REQUIRE_EQ(allowed.status, Status::kOk);
    REQUIRE(allowed.bytes == cpu.bytes);
    const auto allowed_metrics = allowed_backend->take_metrics();
    REQUIRE(allowed_metrics.calls > 0);
    REQUIRE(allowed_metrics.accelerated_calls > 0);
}

TEST(cuda_dglz2_decide_throughput) {
    if (!require_gpu(__func__)) {
        return;
    }
    auto stream = digamma::cuda::Stream::create();
    REQUIRE(stream.ok());

    ParseOptions options;
    options.match_finder = kMaxParams;
    options.rep = true;
    options.search_all_reps = true;

    // `with_oracle` runs the phase-1 sequential parse on the same block and
    // checks it against the CPU reference. The oracle is one thread over the
    // whole block, so it is only run at 256 KiB (the largest agreed oracle
    // size) or below. The periodic text stays at 64 KiB: find_best on periodic
    // data extends to max_length on every position (an existing phase-2 cost,
    // documented in the match finder test), which is quadratic and minutes at
    // 4 MiB.
    const auto measure = [&](const char* label, std::span<const std::byte> data,
                             bool with_oracle) {
        const digamma::cuda::ParseBlock block{data, to_params(options, data.size())};
        digamma::cuda::ParseTiming timing;
        auto decided = digamma::cuda::lz_decide_blocks(
            std::span<const digamma::cuda::ParseBlock>(&block, 1), stream.value(), &timing);
        REQUIRE(decided.ok());

        const double megabytes = static_cast<double>(data.size()) / (1024.0 * 1024.0);
        const double total_ms = timing.total_ms();
        std::printf(
            "[ INFO ] decide %s (%zu KiB, chain %u, lazy %u): chains %.1f MB/s (%.2f ms) | "
            "find_best %.1f MB/s (%.2f ms) | decide %.1f MB/s (%.2f ms) | "
            "parser kernel %.1f MB/s (%.2f ms)\n",
            label, data.size() / 1024, options.match_finder.max_chain,
            options.match_finder.lazy,
            timing.chains_ms > 0.0 ? megabytes / timing.chains_ms * 1000.0 : 0.0,
            timing.chains_ms,
            timing.find_best_ms > 0.0 ? megabytes / timing.find_best_ms * 1000.0 : 0.0,
            timing.find_best_ms,
            timing.decide_ms > 0.0 ? megabytes / timing.decide_ms * 1000.0 : 0.0,
            timing.decide_ms, total_ms > 0.0 ? megabytes / total_ms * 1000.0 : 0.0, total_ms);

        if (!with_oracle) {
            return;
        }
        // These options are cost-aware: the decision kernel reproduces the
        // greedy priced pass exactly (lz_pass.cuh rebuilds the Pareto front from
        // the hash chain), so the oracle's tokens are compared field by field
        // with the CPU reference, exactly like the decide output.
        const std::vector<Token> reference = digamma::codec::dglz2::parse(data, options);
        const auto oracle_start = std::chrono::steady_clock::now();
        auto oracle = digamma::cuda::lz_parse_blocks(
            std::span<const digamma::cuda::ParseBlock>(&block, 1), stream.value());
        const auto oracle_stop = std::chrono::steady_clock::now();
        REQUIRE(oracle.ok());
        require_same_tokens(oracle.value()[0], reference, label, data.size(), options);
        const double oracle_ms =
            std::chrono::duration<double, std::milli>(oracle_stop - oracle_start).count();
        std::printf("[ INFO ] oracle %s (%zu KiB): wall %.1f MB/s (%.2f ms)\n", label,
                    data.size() / 1024, megabytes / oracle_ms * 1000.0, oracle_ms);
    };

    const std::vector<dglz2_test::Corpus> corpora = dglz2_test::corpora();
    const auto corpus_named = [&corpora](const char* name) -> std::span<const std::byte> {
        for (const dglz2_test::Corpus& corpus : corpora) {
            if (corpus.name == name) {
                return corpus.data;
            }
        }
        return {};
    };
    const std::span<const std::byte> random_4m = corpus_named("random_4m");
    REQUIRE(!random_4m.empty());
    measure("max random 4M", random_4m, false);
    measure("max random 256K", random_4m.first(256 * 1024), true);
    measure("max text 64K", dglz2_test::text_bytes(64 * 1024), true);
}
