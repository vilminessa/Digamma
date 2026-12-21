// Parity of the parallel GPU match finder with the sequential reference:
// prev_all/head against insert_upto, find_best_all against MatchFinder, plus a
// kernel-only throughput report.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <vector>

#include "cuda_test_util.hpp"
#include "dglz2_test_support.hpp"
#include "digamma/codec/detail/dglz2/match_finder.hpp"
#include "digamma/cuda/lz_match.hpp"
#include "test.hpp"

namespace {

using digamma::codec::dglz2::kFastParams;
using digamma::codec::dglz2::kMaxParams;
using digamma::codec::dglz2::MatchFinder;
using digamma::codec::dglz2::MatchFinderParams;

constexpr std::uint32_t kNil = 0xFFFFFFFFu;

bool require_gpu(const char* name) {
    return digamma::cuda::test::require_device(name);
}

std::uint32_t hash5(std::span<const std::byte> data, std::uint32_t position,
                    std::uint32_t hash_bits) {
    std::uint32_t low = 0;
    for (int index = 0; index < 4; ++index) {
        low |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(data[position + index]))
               << (8 * index);
    }
    const std::uint32_t high = std::to_integer<std::uint8_t>(data[position + 4]);
    return ((low * 0x9E3779B1u) ^ (high * 0x85EBCA77u)) >> (32 - hash_bits);
}

// The sequential oracle: insert_upto over every position.
void sequential_chains(std::span<const std::byte> data, std::uint32_t hash_bits,
                       std::vector<std::uint32_t>& prev, std::vector<std::uint32_t>& head) {
    head.assign(std::size_t{1} << hash_bits, kNil);
    prev.assign(data.size(), kNil);
    for (std::uint32_t position = 0; position < data.size(); ++position) {
        if (static_cast<std::size_t>(position) + 5 > data.size()) {
            continue;
        }
        const std::uint32_t hash = hash5(data, position, hash_bits);
        prev[position] = head[hash];
        head[hash] = position;
    }
}

// The agreed sizes, capped at the corpus length. The chain test is linear in
// the block size, so it also runs at 1 MiB; the find_best sizes below stay
// capped.
std::vector<std::size_t> sizes_for(std::size_t corpus_size) {
    std::vector<std::size_t> sizes;
    for (const std::size_t size : {std::size_t{1}, std::size_t{5}, std::size_t{15},
                                  std::size_t{16 * 1024}, std::size_t{64 * 1024},
                                  std::size_t{256 * 1024}, std::size_t{1 << 20}}) {
        sizes.push_back(std::min(size, corpus_size));
    }
    std::sort(sizes.begin(), sizes.end());
    sizes.erase(std::unique(sizes.begin(), sizes.end()), sizes.end());
    return sizes;
}

// The hash sizes the chain test compares at one block size: the two fixed ones
// and the size the codec picks for the block.
std::vector<std::uint32_t> hash_bits_set(std::size_t size) {
    std::vector<std::uint32_t> bits{16u, 18u, digamma::codec::dglz2::hash_bits_for_size(size)};
    std::sort(bits.begin(), bits.end());
    bits.erase(std::unique(bits.begin(), bits.end()), bits.end());
    return bits;
}

// find_best is checked at the same shapes but capped at 64 KiB: the exact
// naive comparison is O(match length), so the periodic corpora at 256 KiB cost
// minutes while 64 KiB keeps the semantics and the suite fast.
std::vector<std::size_t> find_best_sizes(std::size_t corpus_size) {
    std::vector<std::size_t> sizes = sizes_for(corpus_size);
    for (std::size_t& size : sizes) {
        size = std::min(size, std::size_t{64 * 1024});
    }
    std::sort(sizes.begin(), sizes.end());
    sizes.erase(std::unique(sizes.begin(), sizes.end()), sizes.end());
    return sizes;
}

// Adversarial shapes: degenerate hash buckets, periodicity, deep 5-gram
// repetition, no matches, tails shorter than the 5-byte hash.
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
    out.push_back(dglz2_test::random_bytes(4096, 3));       // no matches
    out.push_back({std::byte{1}, std::byte{2}, std::byte{3}});  // tail < 5 bytes
    return out;
}

}  // namespace

TEST(cuda_match_finder_chains_match_cpu) {
    if (!require_gpu(__func__)) {
        return;
    }
    auto stream = digamma::cuda::Stream::create();
    REQUIRE(stream.ok());

    std::uint64_t cases = 0;
    const auto check = [&](std::span<const std::byte> data, std::uint32_t hash_bits) {
        std::vector<std::uint32_t> expected_prev;
        std::vector<std::uint32_t> expected_head;
        sequential_chains(data, hash_bits, expected_prev, expected_head);

        auto tables = digamma::cuda::build_match_finder(data, hash_bits, stream.value());
        REQUIRE(tables.ok());
        REQUIRE(tables.value().prev == expected_prev);
        REQUIRE(tables.value().head == expected_head);
        ++cases;
    };

    for (const dglz2_test::Corpus& corpus : dglz2_test::corpora()) {
       for (const std::size_t size : sizes_for(corpus.data.size())) {
            for (const std::uint32_t hash_bits : hash_bits_set(size)) {
                check(std::span<const std::byte>(corpus.data.data(), size), hash_bits);
            }
        }
    }
    for (const std::vector<std::byte>& data : adversarial_inputs()) {
        for (const std::uint32_t hash_bits : hash_bits_set(data.size())) {
            check(data, hash_bits);
        }
    }
    std::printf("[ INFO ] match finder chain parity: %llu case(s)\n",
                static_cast<unsigned long long>(cases));
}

TEST(cuda_match_finder_find_best_matches_cpu) {
    if (!require_gpu(__func__)) {
        return;
    }
    auto stream = digamma::cuda::Stream::create();
    REQUIRE(stream.ok());

    std::uint64_t cases = 0;
    const auto check = [&](std::span<const std::byte> data, const MatchFinderParams& params,
                           std::uint32_t window) {
        const std::uint32_t hash_bits =
            digamma::codec::dglz2::hash_bits_for_size(data.size());
        auto tables = digamma::cuda::build_match_finder(data, hash_bits, stream.value());
        REQUIRE(tables.ok());
        auto matches = digamma::cuda::find_best_all(
            data, tables.value(), params.max_chain, params.nice_len, window,
            digamma::codec::lz::kMaxMatchEnc, stream.value());
        REQUIRE(matches.ok());

        // Sequential oracle: at position p the chain only holds [0, p).
        MatchFinder finder(data, params, window);
        for (std::uint32_t position = 0; position < data.size(); ++position) {
            finder.insert_upto(position);
            const auto best = finder.find_best(position);
            const digamma::cuda::PositionMatch& gpu = matches.value()[position];
            const std::uint32_t expected_length = best ? best->length : 0u;
            const std::uint32_t expected_distance = best ? best->distance : 0u;
            if (gpu.length != expected_length || gpu.distance != expected_distance) {
                std::printf("[ DBG ] p=%u GPU (%u,%u) CPU (%u,%u) chain=%u\n", position,
                            gpu.length, gpu.distance, expected_length, expected_distance,
                            params.max_chain);
            }
            REQUIRE_EQ(gpu.length, expected_length);
            REQUIRE_EQ(gpu.distance, expected_distance);
        }
        ++cases;
    };

    for (const dglz2_test::Corpus& corpus : dglz2_test::corpora()) {
        for (const std::size_t size : find_best_sizes(corpus.data.size())) {
            const std::span<const std::byte> data(corpus.data.data(), size);
            for (const MatchFinderParams& params : {kFastParams, kMaxParams}) {
                for (const std::uint32_t window : {64u << 10, 1u << 24}) {
                    check(data, params, window);
                }
            }
        }
    }
    for (const std::vector<std::byte>& data : adversarial_inputs()) {
        check(data, kMaxParams, 1u << 24);
    }
    std::printf("[ INFO ] match finder find_best parity: %llu case(s)\n",
                static_cast<unsigned long long>(cases));
}

TEST(cuda_match_finder_throughput) {
    if (!require_gpu(__func__)) {
        return;
    }
    auto stream = digamma::cuda::Stream::create();
    REQUIRE(stream.ok());

    const auto measure = [&](const char* label, std::span<const std::byte> data,
                             const MatchFinderParams& params) {
        double chain_ms = 0.0;
        double find_ms = 0.0;
        const std::uint32_t hash_bits =
            digamma::codec::dglz2::hash_bits_for_size(data.size());
        auto tables = digamma::cuda::build_match_finder(data, hash_bits, stream.value(),
                                                        &chain_ms);
        REQUIRE(tables.ok());
        auto matches = digamma::cuda::find_best_all(
            data, tables.value(), params.max_chain, params.nice_len,
            digamma::codec::lz::kMaxWindow, digamma::codec::lz::kMaxMatchEnc, stream.value(),
            &find_ms);
        REQUIRE(matches.ok());
        const double megabytes = static_cast<double>(data.size()) / (1024.0 * 1024.0);
        std::printf("[ INFO ] match finder %s (%zu KiB, hash %u, chain %u): "
                    "chains %.1f MB/s (%.2f ms) | find_best %.1f MB/s (%.2f ms)\n",
                    label, data.size() / 1024, hash_bits, params.max_chain,
                    chain_ms > 0.0 ? megabytes / chain_ms * 1000.0 : 0.0, chain_ms,
                    find_ms > 0.0 ? megabytes / find_ms * 1000.0 : 0.0, find_ms);
    };

    // Random corpora: the exact match length stays short. Periodic data turns
    // the required naive comparison into O(n^2) and measures that, not the
    // finder (the 4 MiB entry is the corpus from corpora()).
    measure("max", dglz2_test::random_bytes(4u << 20, 0xD00Du), kMaxParams);
    measure("fast", dglz2_test::random_bytes(256 * 1024, 7u), kFastParams);
}
