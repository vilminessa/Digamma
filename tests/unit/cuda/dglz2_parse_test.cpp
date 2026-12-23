// Token-level parity of the GPU DGLZ2 parser with the CPU reference: every
// token field is compared on the corpora and a small configuration matrix.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <vector>

#include "cuda_test_util.hpp"
#include "dglz2_test_support.hpp"
#include "digamma/codec/detail/dglz2/match_finder.hpp"
#include "digamma/codec/detail/dglz2/parser.hpp"
#include "digamma/cuda/lz_parse.hpp"
#include "test.hpp"
#include "token_arena.hpp"

namespace {

using digamma::codec::dglz2::kFastParams;
using digamma::codec::dglz2::kMaxParams;
using digamma::codec::dglz2::MatchFinderParams;
using digamma::codec::dglz2::ParseOptions;
using digamma::codec::dglz2::Token;

bool require_gpu(const char* name) {
    return digamma::cuda::test::require_device(name);
}

// agreed matrix: fast/max, rep on/off, search_all_reps on/off, three windows.
std::vector<ParseOptions> option_matrix() {
    std::vector<ParseOptions> out;
    for (const bool max : {false, true}) {
        const MatchFinderParams finder = max ? kMaxParams : kFastParams;
        for (const bool rep : {false, true}) {
            for (const bool search_all : {false, true}) {
                for (const std::uint32_t window :
                     {64u << 10, 1u << 20, 1u << 24}) {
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

// The agreed sizes, capped at the corpus length.
std::vector<std::size_t> sizes_for(std::size_t corpus_size) {
    std::vector<std::size_t> sizes;
    for (const std::size_t size : {std::size_t{1}, std::size_t{5}, std::size_t{15},
                                  std::size_t{16 * 1024}, std::size_t{64 * 1024},
                                  std::size_t{256 * 1024}}) {
        sizes.push_back(std::min(size, corpus_size));
    }
    std::sort(sizes.begin(), sizes.end());
    sizes.erase(std::unique(sizes.begin(), sizes.end()), sizes.end());
    return sizes;
}

// Many short matches: a repeated 5-byte gram followed by a pseudo-random
// separator byte forces short matches every few bytes - well above the initial
// size/4 + 16 token guess, so the token arena has to grow. The pseudo-random
// separators keep long runs from becoming one giant match.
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

void require_same_tokens(const std::vector<digamma::cuda::ParseToken>& gpu,
                          const std::vector<Token>& expected) {
    REQUIRE_EQ(gpu.size(), expected.size());
    for (std::size_t index = 0; index < expected.size(); ++index) {
        const Token& cpu = expected[index];
        const digamma::cuda::ParseToken& token = gpu[index];
        REQUIRE(token.kind == static_cast<std::uint32_t>(cpu.kind));
        REQUIRE_EQ(token.position, cpu.position);
        REQUIRE_EQ(token.length, cpu.length);
        REQUIRE_EQ(token.distance, cpu.distance);
        REQUIRE_EQ(token.rep_index, cpu.rep_index);
    }
}

}  // namespace

TEST(cuda_dglz2_token_arena_policy) {
    using namespace digamma::cuda::detail;
    // Small blocks are capped at the worst case (size + 2).
    REQUIRE_EQ(initial_token_capacity(0), 2u);
    REQUIRE_EQ(initial_token_capacity(1), 3u);
    REQUIRE_EQ(initial_token_capacity(100), 102u);
    // Larger blocks start at size / 4 + 16, well below the worst case.
    REQUIRE_EQ(initial_token_capacity(4096), 1040u);
    REQUIRE_EQ(initial_token_capacity(4u << 20), 1048592u);
    REQUIRE_EQ(max_token_capacity(4u << 20), 4194306u);
    REQUIRE(initial_token_capacity(4u << 20) < max_token_capacity(4u << 20));
    REQUIRE_EQ(token_arena_bytes(initial_token_capacity(4u << 20)),
               std::size_t{20} * 1024 * 1024 + 512);
    REQUIRE(token_arena_bytes(4u << 20) < token_arena_bytes(max_token_capacity(4u << 20)));
    // Growth doubles and never exceeds size + 2.
    REQUIRE_EQ(grow_token_capacity(1048592u, 4u << 20), 2097184u);
    REQUIRE_EQ(grow_token_capacity(2097184u, 4u << 20), 4194306u);
    REQUIRE_EQ(grow_token_capacity(4194306u, 4u << 20), 4194306u);
    REQUIRE_EQ(grow_token_capacity(initial_token_capacity(1), 1), 3u);
    // Wave packing respects the budget (a single oversized block is handled
    // by the caller, which always starts a wave with one block).
    REQUIRE(token_arena_wave_fits(0, kTokenArenaBudgetBytes));
    REQUIRE(token_arena_wave_fits(kTokenArenaBudgetBytes - 1, 1));
    REQUIRE(!token_arena_wave_fits(kTokenArenaBudgetBytes, 1));
    REQUIRE(!token_arena_wave_fits(kTokenArenaBudgetBytes, kTokenArenaBudgetBytes));
}

TEST(cuda_dglz2_parse_rejects_oversized_block) {
    // The token arena is size + 2 tokens: a block size near UINT32_MAX is
    // rejected during validation, before any allocation, and the bogus data
    // pointer is never dereferenced.
    auto stream = digamma::cuda::Stream::create();
    REQUIRE(stream.ok());
    const auto fake = reinterpret_cast<const std::byte*>(std::uintptr_t{0x1000});
    const std::span<const std::byte> data(fake, 0xFFFFFFFE);
    digamma::cuda::ParseParams params;
    const digamma::cuda::ParseBlock block{data, params};
    auto result = digamma::cuda::lz_parse_blocks(
        std::span<const digamma::cuda::ParseBlock>(&block, 1), stream.value());
    REQUIRE(!result.ok());
    REQUIRE_EQ(result.error(), digamma::core::ResourceError::kInvalidArgument);
}

TEST(cuda_dglz2_parse_matches_cpu) {
    if (!require_gpu(__func__)) {
        return;
    }
    auto stream = digamma::cuda::Stream::create();
    REQUIRE(stream.ok());

    std::uint64_t cases = 0;
    for (const dglz2_test::Corpus& corpus : dglz2_test::corpora()) {
        for (const std::size_t size : sizes_for(corpus.data.size())) {
            const std::span<const std::byte> data(corpus.data.data(), size);
            for (const ParseOptions& options : option_matrix()) {
                const std::vector<Token> expected = digamma::codec::dglz2::parse(data, options);

                const digamma::cuda::ParseBlock block{data, to_params(options, data.size())};
                auto actual = digamma::cuda::lz_parse_blocks(
                    std::span<const digamma::cuda::ParseBlock>(&block, 1), stream.value());
                if (!actual.ok()) {
                    std::printf("[ DBG ] %s size=%zu chain=%u -> error %d\n", corpus.name.c_str(),
                                size, options.match_finder.max_chain,
                                static_cast<int>(actual.error()));
                }
                REQUIRE(actual.ok());

                const std::vector<digamma::cuda::ParseToken>& gpu = actual.value()[0];
                if (gpu.size() != expected.size()) {
                    std::printf("[ DBG ] %s size=%zu chain=%u: %zu tokens, CPU has %zu\n",
                                corpus.name.c_str(), size, options.match_finder.max_chain,
                                gpu.size(), expected.size());
                }
                REQUIRE_EQ(gpu.size(), expected.size());
                for (std::size_t index = 0; index < expected.size(); ++index) {
                    const Token& cpu = expected[index];
                    const digamma::cuda::ParseToken& token = gpu[index];
                    const bool same =
                        token.kind == static_cast<std::uint32_t>(cpu.kind) &&
                        token.position == cpu.position && token.length == cpu.length &&
                        token.distance == cpu.distance && token.rep_index == cpu.rep_index;
                    if (!same) {
                        std::printf("[ DBG ] %s size=%zu chain=%u lazy=%u rep=%d all=%d win=%u "
                                    "token %zu: GPU (%u,%u,%u,%u,%d) CPU (%u,%u,%u,%u,%d)\n",
                                    corpus.name.c_str(), size, options.match_finder.max_chain,
                                    options.match_finder.lazy, options.rep ? 1 : 0,
                                    options.search_all_reps ? 1 : 0, options.max_window, index,
                                    token.kind, token.position, token.length, token.distance,
                                    token.rep_index, static_cast<unsigned>(cpu.kind), cpu.position,
                                    cpu.length, cpu.distance, cpu.rep_index);
                    }
                    REQUIRE(same);
                }
                ++cases;
            }
        }
    }
    std::printf("[ INFO ] DGLZ2 parse parity: %llu case(s)\n",
                static_cast<unsigned long long>(cases));
}

TEST(cuda_dglz2_parse_token_arena_grows_and_matches_oracle) {
    if (!require_gpu(__func__)) {
        return;
    }
    auto stream = digamma::cuda::Stream::create();
    REQUIRE(stream.ok());

    const std::vector<std::byte> data = dense_match_bytes(64 * 1024);
    const ParseOptions options;
    const digamma::cuda::ParseBlock block{data, to_params(options, data.size())};
    const std::span<const digamma::cuda::ParseBlock> blocks(&block, 1);

    // Phase-1 oracle (also through the growing arena).
    digamma::cuda::detail::reset_token_arena_stats();
    auto oracle = digamma::cuda::lz_parse_blocks(blocks, stream.value());
    REQUIRE(oracle.ok());
    const std::uint32_t initial = digamma::cuda::detail::initial_token_capacity(data.size());
    const std::size_t worst_case = digamma::cuda::detail::token_arena_bytes(
        digamma::cuda::detail::max_token_capacity(data.size()));
    // The initial guess really is too small for this input.
    REQUIRE(oracle.value()[0].size() > initial);
    const auto& oracle_stats = digamma::cuda::detail::token_arena_stats();
    REQUIRE(oracle_stats.allocations.load() >= 2);
    REQUIRE(oracle_stats.peak_token_bytes.load() < worst_case);

    // Decision kernel: same arena growth, same tokens as the oracle.
    digamma::cuda::detail::reset_token_arena_stats();
    auto decided = digamma::cuda::lz_decide_blocks(blocks, stream.value());
    REQUIRE(decided.ok());
    const auto& stats = digamma::cuda::detail::token_arena_stats();
    REQUIRE(stats.allocations.load() >= 2);
    REQUIRE(stats.peak_token_bytes.load() < worst_case);
    REQUIRE(stats.peak_token_bytes.load() >=
            digamma::cuda::detail::token_arena_bytes(
                digamma::cuda::detail::grow_token_capacity(initial, data.size())));

    const std::vector<digamma::cuda::ParseToken>& gpu_oracle = oracle.value()[0];
    const std::vector<digamma::cuda::ParseToken>& gpu_decided = decided.value()[0];
    REQUIRE_EQ(gpu_decided.size(), gpu_oracle.size());
    for (std::size_t index = 0; index < gpu_oracle.size(); ++index) {
        REQUIRE_EQ(gpu_decided[index].kind, gpu_oracle[index].kind);
        REQUIRE_EQ(gpu_decided[index].position, gpu_oracle[index].position);
        REQUIRE_EQ(gpu_decided[index].length, gpu_oracle[index].length);
        REQUIRE_EQ(gpu_decided[index].distance, gpu_oracle[index].distance);
        REQUIRE_EQ(gpu_decided[index].rep_index, gpu_oracle[index].rep_index);
    }
    std::printf("[ INFO ] growing token arena: %zu tokens, initial capacity %u, peak arena "
                "%zu bytes (worst case %zu)\n",
                gpu_decided.size(), initial, stats.peak_token_bytes.load(), worst_case);
}

TEST(cuda_dglz2_parse_batches_blocks) {
    if (!require_gpu(__func__)) {
        return;
    }
    auto stream = digamma::cuda::Stream::create();
    REQUIRE(stream.ok());

    std::vector<std::vector<std::byte>> datas;
    datas.push_back(dglz2_test::text_bytes(32 * 1024));
    datas.push_back(dense_match_bytes(64 * 1024));  // forces arena growth in the batch
    datas.push_back(dglz2_test::random_bytes(32 * 1024, 7));
    datas.push_back(dglz2_test::pattern_bytes(32 * 1024));

    std::vector<ParseOptions> options_list;
    {
        ParseOptions options;  // fast defaults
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
    {
        ParseOptions options;
        options.max_window = 64u << 10;
        options_list.push_back(options);
    }

    std::vector<digamma::cuda::ParseBlock> blocks;
    std::vector<std::vector<Token>> expected;
    for (std::size_t index = 0; index < datas.size(); ++index) {
        const std::span<const std::byte> data(datas[index].data(), datas[index].size());
        blocks.push_back(digamma::cuda::ParseBlock{data, to_params(options_list[index], data.size())});
        expected.push_back(digamma::codec::dglz2::parse(data, options_list[index]));
    }
    auto actual = digamma::cuda::lz_parse_blocks(blocks, stream.value());
    REQUIRE(actual.ok());
    REQUIRE_EQ(actual.value().size(), expected.size());
    for (std::size_t index = 0; index < expected.size(); ++index) {
        require_same_tokens(actual.value()[index], expected[index]);
    }
}
