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

}  // namespace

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
