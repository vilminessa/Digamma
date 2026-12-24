// DGLZ2 full block decode on the GPU (entropy + LZ reconstruction through the
// block backend), checked against the CPU decompress_into: corpora and
// parameter matrix, a multi-block batch and corrupt payloads.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "cuda_test_util.hpp"
#include "dglz2_test_support.hpp"
#include "digamma/codec/detail/dglz2/streams.hpp"
#include "digamma/codec/detail/lz/varint.hpp"
#include "digamma/codec/detail/rans/model.hpp"
#include "digamma/codec/detail/rans/serialize.hpp"
#include "digamma/codec/dglz2/backend.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"
#include "digamma/codec/rans/codec.hpp"
#include "digamma/cuda/dglz2_block_backend.hpp"
#include "test.hpp"

namespace {

using digamma::codec::dglz2::BackendError;
using digamma::codec::dglz2::BlockDecodeJob;
using digamma::codec::dglz2::Config;
using digamma::codec::dglz2::kMaxBlockSize;
using digamma::codec::dglz2::params_of;
using digamma::codec::dglz2::Status;

bool require_gpu(const char* name) {
    return digamma::cuda::test::require_device(name);
}

std::uint32_t size32(std::span<const std::byte> data) {
    return static_cast<std::uint32_t>(data.size());
}

// Same matrix as the entropy seam test: the full cross product for blocks up to
// 256 KiB, two representative configurations for the bigger corpora.
std::vector<Config> configs_for(std::size_t size) {
    const bool full = size <= (256u << 10);
    std::vector<Config> configs;
    for (std::uint8_t lit = 0; lit <= 3; ++lit) {
        for (const bool adaptive : {false, true}) {
            for (const std::uint32_t lanes : {1u, 8u, 32u}) {
                for (const std::uint8_t shift : {std::uint8_t{0}, std::uint8_t{16}}) {
                    if (!full && (lit != 0 || shift != 16 || lanes == 1)) {
                        continue;
                    }
                    Config config;
                    config.lit_ctx_bits = lit;
                    config.adaptive = adaptive;
                    config.lanes = lanes;
                    config.segment_shift = shift;
                    configs.push_back(config);
                }
            }
        }
    }
    return configs;
}

std::vector<std::byte> cpu_decode(std::span<const std::byte> payload, std::uint32_t size,
                                  const digamma::codec::dglz2::CodecParams& params) {
    std::vector<std::byte> out(size);
    REQUIRE_EQ(digamma::codec::dglz2::decompress_into(payload, out, params, kMaxBlockSize),
               Status::kOk);
    return out;
}

// A DGLZ2 payload whose ML value is 0xFF + the canonical LEB128 of
// (0xFFFFFFFD - 255): matchlen_code = 0xFFFFFFFD, so matchlen_code + 3 wraps
// to 0 in u32. The CPU reference checks the sum in u64 and returns kCorrupt.
std::vector<std::byte> crafted_matchlen_overflow_payload() {
    using namespace digamma::codec;
    constexpr std::uint32_t lanes = 8;
    rans::FrequencyTable uniform{};
    uniform.freq.fill(16);
    rans::build_cum(uniform.freq, uniform.cum);
    const rans::CoderParams coder;

    const auto encode_frame = [&](std::span<const std::byte> symbols) {
        rans::EncoderOutput encoded;
        REQUIRE_EQ(rans::encode(symbols, uniform, coder, lanes, encoded), rans::Status::kOk);
        std::vector<std::byte> frame;
        REQUIRE_EQ(rans::write_frame(encoded, static_cast<std::uint32_t>(symbols.size()), frame),
                   rans::Status::kOk);
        return frame;
    };

    const std::array<std::byte, 4> literals{std::byte{'a'}, std::byte{'a'}, std::byte{'a'},
                                           std::byte{'a'}};
    const std::array<std::byte, 1> ll{std::byte{4}};
    const std::array<std::byte, 1> zero{std::byte{0}};
    std::vector<std::byte> ml{std::byte{0xFF}};
    {
        std::array<std::byte, 8> bytes{};
        const std::size_t written = lz::encode_uleb128(0xFFFFFFFDu - 255, bytes);
        REQUIRE(written > 0);
        ml.insert(ml.end(), bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(written));
    }

    const std::vector<std::byte> lit_frame = encode_frame(literals);
    const std::vector<std::byte> ll_frame = encode_frame(ll);
    const std::vector<std::byte> ml_frame = encode_frame(ml);
    const std::vector<std::byte> d_frame = encode_frame(zero);

    dglz2::BlockHeader header;
    header.flags = dglz2::kHdrFlagWindowBlock;
    header.uncompressed_size = 10;
    header.segment_shift = 16;
    header.stream_mask = 0x3F;  // LIT, LL, ML, D0, D1, D2
    header.num_segments = 1;
    std::vector<std::byte> payload = dglz2::encode_block_header(header);
    for (int stream = 0; stream < 6; ++stream) {
        for (const std::uint16_t frequency : uniform.freq) {
            payload.push_back(static_cast<std::byte>(frequency & 0xFFu));
            payload.push_back(static_cast<std::byte>((frequency >> 8) & 0xFFu));
        }
    }
    const std::array<std::pair<std::uint32_t, std::uint32_t>, 6> entries{
        std::pair{4u, static_cast<std::uint32_t>(lit_frame.size())},
        std::pair{1u, static_cast<std::uint32_t>(ll_frame.size())},
        std::pair{static_cast<std::uint32_t>(ml.size()),
                  static_cast<std::uint32_t>(ml_frame.size())},
        std::pair{1u, static_cast<std::uint32_t>(d_frame.size())},
        std::pair{1u, static_cast<std::uint32_t>(d_frame.size())},
        std::pair{1u, static_cast<std::uint32_t>(d_frame.size())}};
    for (const auto& [raw, comp] : entries) {
        for (const std::uint32_t value : {raw, comp}) {
            for (int index = 0; index < 4; ++index) {
                payload.push_back(static_cast<std::byte>((value >> (8 * index)) & 0xFFu));
            }
        }
    }
    for (const std::vector<std::byte>* frame :
         {&lit_frame, &ll_frame, &ml_frame, &d_frame, &d_frame, &d_frame}) {
        payload.insert(payload.end(), frame->begin(), frame->end());
    }
    return payload;
}

}  // namespace

TEST(cuda_dglz2_block_backend_matchlen_overflow) {
    if (!require_gpu(__func__)) {
        return;
    }
    const std::vector<std::byte> payload = crafted_matchlen_overflow_payload();
    constexpr std::uint32_t size = 10;
    const digamma::codec::dglz2::CodecParams params;

    std::vector<std::byte> cpu_out(size);
    REQUIRE_EQ(digamma::codec::dglz2::decompress_into(payload, cpu_out, params, kMaxBlockSize),
               Status::kCorrupt);

    const std::unique_ptr<digamma::codec::dglz2::BlockBackend> backend =
        digamma::cuda::make_cuda_block_backend();
    std::vector<std::byte> gpu_out(size);
    std::array<Status, 1> statuses{Status::kOk};
    const BlockDecodeJob job{payload, size, kMaxBlockSize, params, 0};
    REQUIRE_EQ(backend->decode(std::span<const BlockDecodeJob>(&job, 1), gpu_out, statuses),
               BackendError::kOk);
    REQUIRE_EQ(statuses[0], Status::kCorrupt);
}

TEST(cuda_dglz2_block_backend_decodes_cpu_payloads) {
    if (!require_gpu(__func__)) {
        return;
    }
    const std::unique_ptr<digamma::codec::dglz2::BlockBackend> backend =
        digamma::cuda::make_cuda_block_backend();
    REQUIRE(backend != nullptr);

    std::uint64_t cases = 0;
    for (const dglz2_test::Corpus& corpus : dglz2_test::corpora()) {
        for (const Config& config : configs_for(corpus.data.size())) {
            const auto payload = digamma::codec::dglz2::compress(corpus.data, config);
            REQUIRE_EQ(payload.status, Status::kOk);
            const auto params = params_of(config);
            const std::vector<std::byte> expected =
                cpu_decode(payload.bytes, size32(corpus.data), params);

            std::vector<std::byte> out(corpus.data.size());
            std::array<Status, 1> statuses{Status::kInvalid};
            const BlockDecodeJob job{payload.bytes, size32(corpus.data), kMaxBlockSize, params, 0};
            REQUIRE_EQ(backend->decode(std::span<const BlockDecodeJob>(&job, 1), out, statuses),
                       BackendError::kOk);
            REQUIRE_EQ(statuses[0], Status::kOk);
            REQUIRE(out == expected);
            ++cases;
        }
    }
    const digamma::codec::dglz2::BlockMetrics metrics = backend->take_metrics();
    REQUIRE(metrics.calls > 0);
    // Every block went through the GPU entropy stage and the GPU
    // reconstruction: the count proves there was no silent CPU fallback.
    REQUIRE_EQ(metrics.accelerated_blocks, cases);
    std::printf("[ INFO ] block decode: %llu block(s), %llu raw byte(s), reconstruction "
                "%.3f ms\n",
                static_cast<unsigned long long>(metrics.accelerated_blocks),
                static_cast<unsigned long long>(metrics.raw_bytes),
                static_cast<double>(metrics.reconstruct_ns) / 1e6);
}

TEST(cuda_dglz2_block_backend_batch) {
    if (!require_gpu(__func__)) {
        return;
    }
    const std::unique_ptr<digamma::codec::dglz2::BlockBackend> backend =
        digamma::cuda::make_cuda_block_backend();
    REQUIRE(backend != nullptr);

    const std::vector<std::vector<std::byte>> datas{
        dglz2_test::text_bytes(5000), dglz2_test::json_bytes(),
        dglz2_test::rep_bytes(64 * 1024)};
    Config config;
    config.lit_ctx_bits = 3;
    config.adaptive = false;
    const auto params = params_of(config);

    std::vector<std::vector<std::byte>> payloads;
    std::vector<BlockDecodeJob> jobs;
    std::vector<std::byte> out;
    std::vector<std::vector<std::byte>> expected;
    std::uint32_t offset = 0;
    for (const std::vector<std::byte>& data : datas) {
        const auto payload = digamma::codec::dglz2::compress(data, config);
        REQUIRE_EQ(payload.status, Status::kOk);
        payloads.push_back(payload.bytes);
        expected.push_back(cpu_decode(payloads.back(), size32(data), params));
        out.resize(offset + data.size());
        jobs.push_back(BlockDecodeJob{payloads.back(), size32(data), kMaxBlockSize, params,
                                      offset});
        offset += static_cast<std::uint32_t>(data.size());
    }

    std::array<Status, 3> statuses{Status::kInvalid, Status::kInvalid, Status::kInvalid};
    REQUIRE_EQ(backend->decode(jobs, out, statuses), BackendError::kOk);
    std::uint32_t position = 0;
    for (std::size_t index = 0; index < datas.size(); ++index) {
        REQUIRE_EQ(statuses[index], Status::kOk);
        REQUIRE(std::equal(expected[index].begin(), expected[index].end(),
                           out.begin() + position));
        position += static_cast<std::uint32_t>(datas[index].size());
    }
    REQUIRE_EQ(backend->take_metrics().accelerated_blocks, std::uint64_t{3});
}

TEST(cuda_dglz2_block_backend_negatives) {
    if (!require_gpu(__func__)) {
        return;
    }
    const std::unique_ptr<digamma::codec::dglz2::BlockBackend> backend =
        digamma::cuda::make_cuda_block_backend();
    REQUIRE(backend != nullptr);

    Config config;
    config.lit_ctx_bits = 3;
    config.adaptive = false;
    const auto params = params_of(config);
    const std::vector<std::byte> data = dglz2_test::text_bytes(5000);
    const auto payload = digamma::codec::dglz2::compress(data, config);
    REQUIRE_EQ(payload.status, Status::kOk);
    const auto layout = dglz2_test::layout_of(payload.bytes, config.lit_ctx_bits);

    std::vector<std::vector<std::byte>> mutations;
    {
        std::vector<std::byte> truncated(payload.bytes.begin(), payload.bytes.end() - 1);
        mutations.push_back(std::move(truncated));
    }
    {
        std::vector<std::byte> corrupted = payload.bytes;
        corrupted[layout.frames_offset] ^= std::byte{0xFF};
        mutations.push_back(std::move(corrupted));
    }
    {
        std::vector<std::byte> corrupted = payload.bytes;
        corrupted[layout.directory_offset] = std::byte{0x7F};  // impossible raw size
        mutations.push_back(std::move(corrupted));
    }

    for (const std::vector<std::byte>& mutated : mutations) {
        std::vector<std::byte> cpu_out(data.size());
        const Status cpu_status = digamma::codec::dglz2::decompress_into(
            mutated, cpu_out, params, kMaxBlockSize);

        std::vector<std::byte> out(data.size());
        std::array<Status, 1> statuses{Status::kOk};
        const BlockDecodeJob job{mutated, size32(data), kMaxBlockSize, params, 0};
        REQUIRE_EQ(backend->decode(std::span<const BlockDecodeJob>(&job, 1), out, statuses),
                   BackendError::kOk);
        REQUIRE_EQ(statuses[0], cpu_status);
    }
}

TEST(cuda_dglz2_block_backend_zero_budget_falls_back) {
    if (!require_gpu(__func__)) {
        return;
    }
    // Zero is "no VRAM": the backend declines, decompress_into falls back to the
    // CPU and the result stays correct.
    const std::unique_ptr<digamma::codec::dglz2::BlockBackend> backend =
        digamma::cuda::make_cuda_block_backend(0);
    REQUIRE(backend != nullptr);
    const std::vector<std::byte> data = dglz2_test::text_bytes(5000);
    const auto payload = digamma::codec::dglz2::compress(data, Config{});
    REQUIRE_EQ(payload.status, Status::kOk);
    const auto params = params_of(Config{});

    std::vector<std::byte> out(data.size());
    REQUIRE_EQ(digamma::codec::dglz2::decompress_into(payload.bytes, out, params, kMaxBlockSize,
                                                     backend.get()),
               Status::kOk);
    REQUIRE(out == data);
    REQUIRE_EQ(backend->take_metrics().accelerated_blocks, std::uint64_t{0});
}
