// CUDA adapter for the DGLZ rANS backend seam: byte parity with the CPU
// backend, status parity on broken payloads, budget decline, determinism and
// metrics.

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string_view>
#include <vector>

#include "cuda_test_util.hpp"
#include "digamma/codec/dglz/backend.hpp"
#include "digamma/codec/dglz/dglz.hpp"
#include "digamma/codec/detail/dglz/token_block.hpp"
#include "digamma/codec/detail/lz/header.hpp"
#include "digamma/codec/detail/lz/streams.hpp"
#include "digamma/cuda/rans_backend.hpp"
#include "test.hpp"

namespace {

using digamma::codec::dglz::Config;
using digamma::codec::dglz::RansBackend;
using digamma::codec::dglz::RansBackendMetrics;
using digamma::codec::dglz::Status;
using digamma::codec::dglz::TokenBlock;
using digamma::codec::lz::kStreamCount;

bool require_gpu(const char* name) {
    return digamma::cuda::test::require_device(name);
}

enum class Corpus { kText, kRandom, kZeros, kMixed };

std::vector<std::byte> make_data(Corpus corpus, std::size_t size, std::uint32_t seed) {
    constexpr std::string_view kText =
        "the quick brown fox jumps over the lazy dog; GPU rANS decodes DGLZ token streams. ";
    std::mt19937 rng(seed);
    std::vector<std::byte> data(size);
    for (std::size_t index = 0; index < size; ++index) {
        std::uint8_t value = 0;
        switch (corpus) {
            case Corpus::kText:
                value = static_cast<std::uint8_t>(kText[(index + (rng() & 15u)) % kText.size()]);
                break;
            case Corpus::kRandom:
                value = static_cast<std::uint8_t>(rng() & 0xFFu);
                break;
            case Corpus::kZeros:
                value = 0;
                break;
            case Corpus::kMixed:
                switch ((index / 4096) % 3) {
                    case 0:
                        value = static_cast<std::uint8_t>(rng() & 0xFFu);
                        break;
                    case 1:
                        value = 0;
                        break;
                    default:
                        value = static_cast<std::uint8_t>(kText[index % kText.size()]);
                        break;
                }
                break;
        }
        data[index] = static_cast<std::byte>(value);
    }
    return data;
}

std::vector<std::byte> compress_ok(std::span<const std::byte> data, bool max) {
    Config config;
    config.max = max;
    const auto result = digamma::codec::dglz::compress(data, config);
    REQUIRE(result.ok());
    return result.bytes;
}

// Config that always tries the accelerated backend.
Config accelerated_config(RansBackend* backend) {
    Config config;
    config.rans_backend = backend;
    config.min_accel_payload = 0;
    config.min_accel_raw = 0;
    return config;
}

TokenBlock tokens_ok(std::span<const std::byte> payload, std::uint32_t expected_size,
                     RansBackend* backend) {
    TokenBlock block;
    const Config config = backend != nullptr ? accelerated_config(backend) : Config{};
    REQUIRE_EQ(digamma::codec::dglz::decode_token_streams(payload, expected_size, config, block),
               Status::kOk);
    return block;
}

void require_same_streams(const TokenBlock& reference, const TokenBlock& candidate) {
    for (std::size_t stream = 0; stream < kStreamCount; ++stream) {
        REQUIRE(reference.streams.data[stream] == candidate.streams.data[stream]);
        REQUIRE(reference.streams.segment_sizes[stream] ==
                candidate.streams.segment_sizes[stream]);
    }
    REQUIRE_EQ(reference.header.uncompressed_size, candidate.header.uncompressed_size);
}

std::uint32_t load_u32(std::span<const std::byte> data, std::size_t offset) {
    std::uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
        value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(data[offset + index]))
                 << (8 * index);
    }
    return value;
}

std::vector<std::byte> with_u32(std::span<const std::byte> payload, std::size_t offset,
                               std::uint32_t value) {
    std::vector<std::byte> copy(payload.begin(), payload.end());
    for (int index = 0; index < 4; ++index) {
        copy[offset + index] = static_cast<std::byte>((value >> (8 * index)) & 0xFFu);
    }
    return copy;
}

std::vector<std::byte> with_byte(std::span<const std::byte> payload, std::size_t offset,
                                std::uint8_t value) {
    std::vector<std::byte> copy(payload.begin(), payload.end());
    copy[offset] = static_cast<std::byte>(value);
    return copy;
}

// Offsets of the frame directory inside a DGLZ payload.
struct Layout {
    std::uint8_t stream_mask = 0;
    std::uint32_t num_segments = 0;
    std::size_t directory_offset = 0;
    std::size_t frames_offset = 0;
};

Layout layout_of(std::span<const std::byte> payload) {
    const std::optional<digamma::codec::lz::LzHeader> header =
        digamma::codec::lz::decode_header(payload);
    REQUIRE(header.has_value());
    Layout layout;
    layout.stream_mask = header->stream_mask;
    layout.num_segments = header->num_segments;
    const std::size_t streams = static_cast<std::size_t>(std::popcount(header->stream_mask));
    // Each present stream has one 256-entry u16 table (512 bytes).
    layout.directory_offset = digamma::codec::lz::kLzHeaderSize + streams * 512;
    layout.frames_offset = layout.directory_offset + streams * layout.num_segments * 8;
    return layout;
}

// Decodes the same payload with the CPU backend and with the CUDA backend and
// requires the same status.
void require_status_parity(std::span<const std::byte> payload, std::uint32_t expected_size,
                           RansBackend& cuda_backend) {
    TokenBlock cpu_block;
    const Status cpu_status =
        digamma::codec::dglz::decode_token_streams(payload, expected_size, Config{}, cpu_block);

    TokenBlock gpu_block;
    const Status gpu_status = digamma::codec::dglz::decode_token_streams(
        payload, expected_size, accelerated_config(&cuda_backend), gpu_block);
    REQUIRE_EQ(gpu_status, cpu_status);
}

}  // namespace

TEST(cuda_dglz_backend_matches_cpu) {
    if (!require_gpu(__func__)) {
        return;
    }
    const std::unique_ptr<RansBackend> cuda_backend = digamma::cuda::make_cuda_rans_backend();
    REQUIRE(cuda_backend != nullptr);

    for (const Corpus corpus : {Corpus::kText, Corpus::kRandom, Corpus::kZeros, Corpus::kMixed}) {
        for (const std::size_t size :
             {std::size_t{256} << 10, std::size_t{1} << 20, std::size_t{4} << 20}) {
            for (const bool max : {false, true}) {
                const std::vector<std::byte> data =
                    make_data(corpus, size, static_cast<std::uint32_t>(size + (max ? 1 : 0)));
                const std::vector<std::byte> payload = compress_ok(data, max);
                const auto raw_size = static_cast<std::uint32_t>(size);

                const TokenBlock cpu_block = tokens_ok(payload, raw_size, nullptr);
                const TokenBlock gpu_block = tokens_ok(payload, raw_size, cuda_backend.get());
                require_same_streams(cpu_block, gpu_block);

                const RansBackendMetrics metrics = cuda_backend->take_metrics();
                REQUIRE_EQ(metrics.calls, std::uint64_t{1});
                REQUIRE_EQ(metrics.accelerated_calls, std::uint64_t{1});
                REQUIRE(metrics.frames > 0);
                REQUIRE_EQ(metrics.raw_bytes, gpu_block.streams.total_size());

                const auto decompressed =
                    digamma::codec::dglz::decompress(payload, raw_size, Config{});
                REQUIRE(decompressed.ok());
                REQUIRE(decompressed.bytes == data);
            }
        }
    }
}

TEST(cuda_dglz_backend_status_parity) {
    if (!require_gpu(__func__)) {
        return;
    }
    const std::unique_ptr<RansBackend> cuda_backend = digamma::cuda::make_cuda_rans_backend();
    REQUIRE(cuda_backend != nullptr);

    const std::vector<std::byte> data = make_data(Corpus::kMixed, 1u << 20, 123);
    const std::vector<std::byte> payload = compress_ok(data, false);
    const auto size = static_cast<std::uint32_t>(data.size());
    const std::span<const std::byte> view(payload);
    const Layout layout = layout_of(view);
    constexpr std::uint32_t lanes = 8;

    require_status_parity(view, size, *cuda_backend);  // baseline: both kOk

    // Whole-payload truncation.
    require_status_parity(view.first(view.size() - 1), size, *cuda_backend);

    // First frame mutations.
    const std::size_t frame = layout.frames_offset;
    const std::uint32_t first_raw = load_u32(view, layout.directory_offset);
    const std::uint32_t first_comp = load_u32(view, layout.directory_offset + 4);
    REQUIRE(first_comp > 4 + 8 * lanes);

    // state[0]
    require_status_parity(with_u32(view, frame + 4, load_u32(view, frame + 4) ^ 0x1000u), size,
                          *cuda_backend);
    // States outside [1, 2^31): kInvalid on the CPU, and the CUDA path must
    // report the same data status through the host validation.
    for (const std::uint32_t invalid_state : {0u, 1u << 31}) {
        const std::vector<std::byte> mutated = with_u32(view, frame + 4, invalid_state);
        TokenBlock block;
        REQUIRE_EQ(digamma::codec::dglz::decode_token_streams(
                       mutated, size, accelerated_config(cuda_backend.get()), block),
                   Status::kInvalid);
        require_status_parity(mutated, size, *cuda_backend);
    }
    // lane_len: balanced change (sum stays the same)
    {
        const std::size_t lengths = frame + 4 + 4 * lanes;
        REQUIRE(load_u32(view, lengths + 4) > 0);
        std::vector<std::byte> copy = with_u32(view, lengths, load_u32(view, lengths) + 1);
        copy = with_u32(copy, lengths + 4, load_u32(copy, lengths + 4) - 1);
        require_status_parity(copy, size, *cuda_backend);
    }
    // lane_len: unbalanced (sum mismatch)
    {
        const std::size_t lengths = frame + 4 + 4 * lanes;
        require_status_parity(with_u32(view, lengths, load_u32(view, lengths) + 1), size,
                              *cuda_backend);
    }
    // Raw size in the frame header
    require_status_parity(with_u32(view, frame, first_raw + 1), size, *cuda_backend);
    // Last region byte
    require_status_parity(
        with_byte(view, frame + first_comp - 1,
                  static_cast<std::uint8_t>(std::to_integer<std::uint8_t>(
                                                view[frame + first_comp - 1]) ^
                                            0xFFu)),
        size, *cuda_backend);
}

TEST(cuda_dglz_backend_declines_tiny_budget) {
    if (!require_gpu(__func__)) {
        return;
    }
    const std::unique_ptr<RansBackend> limited = digamma::cuda::make_cuda_rans_backend(1);
    REQUIRE(limited != nullptr);

    const std::vector<std::byte> data = make_data(Corpus::kText, 1u << 20, 11);
    const std::vector<std::byte> payload = compress_ok(data, false);
    const auto size = static_cast<std::uint32_t>(data.size());

    const TokenBlock gpu_block = tokens_ok(payload, size, limited.get());
    const RansBackendMetrics metrics = limited->take_metrics();
    REQUIRE_EQ(metrics.calls, std::uint64_t{1});
    REQUIRE_EQ(metrics.accelerated_calls, std::uint64_t{0});  // declined, DGLZ fell back
    REQUIRE_EQ(metrics.kernel_ns, std::uint64_t{0});

    const TokenBlock cpu_block = tokens_ok(payload, size, nullptr);
    require_same_streams(cpu_block, gpu_block);
}

TEST(cuda_dglz_backend_zero_budget_declines) {
    if (!require_gpu(__func__)) {
        return;
    }
    const std::vector<std::byte> data = make_data(Corpus::kText, 1u << 20, 13);
    const std::vector<std::byte> payload = compress_ok(data, false);
    const auto size = static_cast<std::uint32_t>(data.size());

    // Zero is a real budget of zero bytes ("no VRAM"), not "unlimited": the
    // backend declines and DGLZ falls back to the CPU.
    const std::unique_ptr<RansBackend> zero = digamma::cuda::make_cuda_rans_backend(0);
    REQUIRE(zero != nullptr);
    const TokenBlock zero_block = tokens_ok(payload, size, zero.get());
    const RansBackendMetrics zero_metrics = zero->take_metrics();
    REQUIRE_EQ(zero_metrics.calls, std::uint64_t{1});
    REQUIRE_EQ(zero_metrics.accelerated_calls, std::uint64_t{0});
    const TokenBlock cpu_block = tokens_ok(payload, size, nullptr);
    require_same_streams(cpu_block, zero_block);

    // "No limit" is an explicit sentinel, and it does accelerate the payload.
    const std::unique_ptr<RansBackend> unlimited =
        digamma::cuda::make_cuda_rans_backend(digamma::cuda::kUnlimitedVramBytes);
    REQUIRE(unlimited != nullptr);
    const TokenBlock unlimited_block = tokens_ok(payload, size, unlimited.get());
    REQUIRE_EQ(unlimited->take_metrics().accelerated_calls, std::uint64_t{1});
    require_same_streams(cpu_block, unlimited_block);
}

TEST(cuda_dglz_backend_deterministic) {
    if (!require_gpu(__func__)) {
        return;
    }
    const std::unique_ptr<RansBackend> cuda_backend = digamma::cuda::make_cuda_rans_backend();
    REQUIRE(cuda_backend != nullptr);
    const std::vector<std::byte> data = make_data(Corpus::kMixed, 1u << 20, 77);
    const std::vector<std::byte> payload = compress_ok(data, false);
    const auto size = static_cast<std::uint32_t>(data.size());

    const TokenBlock first = tokens_ok(payload, size, cuda_backend.get());
    const TokenBlock second = tokens_ok(payload, size, cuda_backend.get());
    require_same_streams(first, second);
    (void)cuda_backend->take_metrics();
}

TEST(cuda_dglz_backend_metrics) {
    if (!require_gpu(__func__)) {
        return;
    }
    const std::unique_ptr<RansBackend> cuda_backend = digamma::cuda::make_cuda_rans_backend();
    REQUIRE(cuda_backend != nullptr);
    const std::vector<std::byte> data = make_data(Corpus::kText, 1u << 20, 5);
    const std::vector<std::byte> payload = compress_ok(data, false);
    (void)tokens_ok(payload, static_cast<std::uint32_t>(data.size()), cuda_backend.get());

    const RansBackendMetrics metrics = cuda_backend->take_metrics();
    REQUIRE_EQ(metrics.calls, std::uint64_t{1});
    REQUIRE_EQ(metrics.accelerated_calls, std::uint64_t{1});
    REQUIRE(metrics.frames > 0);
    REQUIRE(metrics.raw_bytes > 0);
    REQUIRE(metrics.h2d_ns > 0);
    REQUIRE(metrics.kernel_ns > 0);
    REQUIRE(metrics.d2h_ns > 0);

    // take_metrics() resets the counters.
    const RansBackendMetrics again = cuda_backend->take_metrics();
    REQUIRE_EQ(again.calls, std::uint64_t{0});
    REQUIRE_EQ(again.frames, std::uint64_t{0});
}

TEST(cuda_dglz_backend_speed) {
    if (!require_gpu(__func__)) {
        return;
    }
    const std::vector<std::byte> data = make_data(Corpus::kMixed, 4u << 20, 321);
    const std::vector<std::byte> payload = compress_ok(data, false);
    const auto size = static_cast<std::uint32_t>(data.size());
    const std::unique_ptr<RansBackend> cuda_backend = digamma::cuda::make_cuda_rans_backend();
    REQUIRE(cuda_backend != nullptr);

    const auto measure = [&](RansBackend* backend) {
        double best = 0.0;
        for (int repeat = 0; repeat < 3; ++repeat) {
            const Config config = backend != nullptr ? accelerated_config(backend) : Config{};
            TokenBlock block;
            const auto start = std::chrono::steady_clock::now();
            const Status status =
                digamma::codec::dglz::decode_token_streams(payload, size, config, block);
            const auto stop = std::chrono::steady_clock::now();
            REQUIRE_EQ(status, Status::kOk);
            const double seconds = std::chrono::duration<double>(stop - start).count();
            if (repeat == 0 || seconds < best) {
                best = seconds;
            }
        }
        return best;
    };

    const double cpu_seconds = measure(nullptr);
    const double gpu_seconds = measure(cuda_backend.get());
    const double bytes = static_cast<double>(size);
    std::printf("[ INFO ] DGLZ rANS stage, 4 MiB block: CPU %.2f GB/s | GPU %.2f GB/s | "
                "speedup x%.2f\n",
                bytes / cpu_seconds / 1e9, bytes / gpu_seconds / 1e9, cpu_seconds / gpu_seconds);
    (void)cuda_backend->take_metrics();
}
