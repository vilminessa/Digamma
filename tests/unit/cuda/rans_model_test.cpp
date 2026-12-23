// GPU model building of DGLZ2 (histograms + normalize) and the GPU encode path
// checked against the CPU reference: byte-identical payloads, a full GPU
// round-trip through the block decoder and edge distributions.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "cuda_test_util.hpp"
#include "dglz2_test_support.hpp"
#include "digamma/codec/detail/rans/model.hpp"
#include "digamma/codec/dglz2/backend.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"
#include "digamma/cuda/dglz2_backend.hpp"
#include "digamma/cuda/dglz2_block_backend.hpp"
#include "test.hpp"

namespace {

using digamma::codec::dglz2::BackendError;
using digamma::codec::dglz2::BlockDecodeJob;
using digamma::codec::dglz2::Config;
using digamma::codec::dglz2::kMaxBlockSize;
using digamma::codec::dglz2::LitTables;
using digamma::codec::dglz2::ModelJob;
using digamma::codec::dglz2::params_of;
using digamma::codec::dglz2::Status;
using digamma::codec::rans::FrequencyTable;

bool require_gpu(const char* name) {
    return digamma::cuda::test::require_device(name);
}

std::uint32_t size32(std::span<const std::byte> data) {
    return static_cast<std::uint32_t>(data.size());
}

// The parameter matrix of the agreed plan, sampled for the big corpora.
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

}  // namespace

TEST(cuda_rans_model_normalize_matches_cpu) {
    if (!require_gpu(__func__)) {
        return;
    }
    const std::unique_ptr<digamma::codec::dglz2::Backend> cuda =
        digamma::cuda::make_cuda_entropy_backend();
    const std::unique_ptr<digamma::codec::dglz2::Backend> cpu =
        digamma::codec::dglz2::make_cpu_entropy_backend();
    REQUIRE(cuda != nullptr);
    REQUIRE(cpu != nullptr);

    // Edge distributions: one symbol, uniform, skewed, a two-symbol table
    // (minimum frequency 1) and a dominant symbol with a long tail.
    std::vector<std::vector<std::byte>> streams;
    streams.push_back(std::vector<std::byte>(5000, std::byte{7}));
    {
        std::vector<std::byte> uniform;
        for (int index = 0; index < 4096; ++index) {
            uniform.push_back(static_cast<std::byte>(index & 0xFF));
        }
        streams.push_back(std::move(uniform));
    }
    {
        std::vector<std::byte> skewed;
        for (int index = 0; index < 10000; ++index) {
            skewed.push_back(static_cast<std::byte>(index % 10 == 0 ? 0 : 1 + index % 7));
        }
        streams.push_back(std::move(skewed));
    }
    streams.push_back(
        std::vector<std::byte>{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}});
    {
        std::vector<std::byte> tail(70000, std::byte{9});
        for (int index = 0; index < 300; ++index) {
            tail.push_back(static_cast<std::byte>(index));
        }
        streams.push_back(std::move(tail));
    }

    for (const std::vector<std::byte>& stream : streams) {
        std::vector<std::vector<std::byte>> all(8);
        all[0] = stream;
        all[1] = std::vector<std::byte>(64, std::byte{3});
        const ModelJob job{all, {}, 0, false};
        std::array<FrequencyTable, 8> cuda_tables{};
        std::array<FrequencyTable, 8> cpu_tables{};
        LitTables cuda_lit{};
        LitTables cpu_lit{};
        REQUIRE_EQ(cuda->build_models(job, cuda_tables, cuda_lit).status, Status::kOk);
        REQUIRE_EQ(cpu->build_models(job, cpu_tables, cpu_lit).status, Status::kOk);
        for (std::size_t index = 0; index < 8; ++index) {
            REQUIRE(cuda_tables[index].freq == cpu_tables[index].freq);
        }

        // The reference is exactly normalize() of the histogram, and the
        // result sums to M.
        std::array<std::uint64_t, 256> histogram{};
        for (const std::byte value : stream) {
            ++histogram[std::to_integer<std::size_t>(value)];
        }
        std::array<std::uint16_t, 256> expected{};
        REQUIRE_EQ(digamma::codec::rans::normalize(histogram, stream.size(), 4096, expected),
                   digamma::codec::rans::Status::kOk);
        REQUIRE(cuda_tables[0].freq == expected);
        std::uint32_t sum = 0;
        for (const std::uint16_t frequency : cuda_tables[0].freq) {
            sum += frequency;
        }
        REQUIRE_EQ(sum, std::uint32_t{4096});
    }
}

TEST(cuda_rans_model_lit_contexts_match_cpu) {
    if (!require_gpu(__func__)) {
        return;
    }
    const std::unique_ptr<digamma::codec::dglz2::Backend> cuda =
        digamma::cuda::make_cuda_entropy_backend();
    const std::unique_ptr<digamma::codec::dglz2::Backend> cpu =
        digamma::codec::dglz2::make_cpu_entropy_backend();

    const std::vector<std::byte> literals = dglz2_test::text_bytes(20000);
    for (std::uint8_t ctx_bits = 0; ctx_bits <= 3; ++ctx_bits) {
        // Two segments: the context chain restarts at the second one.
        const std::array<std::uint32_t, 2> segments{7000, 13000};
        std::vector<std::vector<std::byte>> all(8);
        all[0] = literals;
        const ModelJob job{all, segments, ctx_bits, true};
        std::array<FrequencyTable, 8> cuda_tables{};
        std::array<FrequencyTable, 8> cpu_tables{};
        LitTables cuda_lit{};
        LitTables cpu_lit{};
        REQUIRE_EQ(cuda->build_models(job, cuda_tables, cuda_lit).status, Status::kOk);
        REQUIRE_EQ(cpu->build_models(job, cpu_tables, cpu_lit).status, Status::kOk);
        REQUIRE_EQ(cuda_lit.ctx_bits, ctx_bits);
        REQUIRE_EQ(cuda_lit.presence, cpu_lit.presence);
        REQUIRE_EQ(cuda_lit.tables.size(), cpu_lit.tables.size());
        for (std::size_t context = 0; context < (std::size_t{1} << ctx_bits); ++context) {
            if (((static_cast<unsigned>(cuda_lit.presence[context / 8]) >> (context % 8)) & 1u) ==
                0u) {
                continue;
            }
            REQUIRE(cuda_lit.tables[context].freq == cpu_lit.tables[context].freq);
        }
    }

    // 16 contexts do not fit the LIT kernels' shared memory: the model stage
    // declines (the codec finishes the block on the CPU), while the CPU
    // reference builds all 16 tables.
    {
        const std::array<std::uint32_t, 2> segments{7000, 13000};
        std::vector<std::vector<std::byte>> all(8);
        all[0] = literals;
        const ModelJob job{all, segments, 4, true};
        std::array<FrequencyTable, 8> cuda_tables{};
        std::array<FrequencyTable, 8> cpu_tables{};
        LitTables cuda_lit{};
        LitTables cpu_lit{};
        REQUIRE_EQ(cuda->build_models(job, cuda_tables, cuda_lit).error,
                   BackendError::kDeclined);
        REQUIRE_EQ(cpu->build_models(job, cpu_tables, cpu_lit).status, Status::kOk);
        REQUIRE_EQ(cpu_lit.tables.size(), std::size_t{16});
        // The declined stage leaves the CUDA LitTables untouched.
        REQUIRE_EQ(cuda_lit.tables.size(), std::size_t{0});
    }
}

TEST(cuda_rans_model_lit_segments_and_ctx_bits) {
    if (!require_gpu(__func__)) {
        return;
    }
    const std::unique_ptr<digamma::codec::dglz2::Backend> cuda =
        digamma::cuda::make_cuda_entropy_backend();
    const std::unique_ptr<digamma::codec::dglz2::Backend> cpu =
        digamma::codec::dglz2::make_cpu_entropy_backend();
    REQUIRE(cuda != nullptr);
    REQUIRE(cpu != nullptr);

    std::vector<std::vector<std::byte>> all(8);
    all[0] = dglz2_test::text_bytes(4000);
    std::array<FrequencyTable, 8> cuda_tables{};
    std::array<FrequencyTable, 8> cpu_tables{};
    LitTables cuda_lit{};
    LitTables cpu_lit{};

    // With lit_ctx the per-segment counts must describe exactly the LIT
    // stream: a smaller sum would build a different model, a larger one reads
    // past it. The CPU reference rejects both.
    for (const std::vector<std::uint32_t>& segments :
         {std::vector<std::uint32_t>{2000, 1999}, std::vector<std::uint32_t>{2000, 2001}}) {
        const ModelJob job{all, segments, 3, true};
        REQUIRE_EQ(cuda->build_models(job, cuda_tables, cuda_lit).status, Status::kInvalid);
        REQUIRE_EQ(cpu->build_models(job, cpu_tables, cpu_lit).status, Status::kInvalid);
    }

    // Without lit_ctx the LIT stream is not context-modelled: the segments are
    // ignored (these values would read far past the stream if the kernel used
    // them) and ctx_bits is not capped at the kernels' shared-memory limit.
    for (const std::uint8_t ctx_bits : {std::uint8_t{0}, std::uint8_t{8}}) {
        const std::vector<std::uint32_t> garbage{0xFFFFFFFFu, 0xFFFFFFFFu};
        const ModelJob job{all, garbage, ctx_bits, false};
        REQUIRE_EQ(cuda->build_models(job, cuda_tables, cuda_lit).status, Status::kOk);
        REQUIRE_EQ(cpu->build_models(job, cpu_tables, cpu_lit).status, Status::kOk);
        for (std::size_t index = 0; index < 8; ++index) {
            REQUIRE(cuda_tables[index].freq == cpu_tables[index].freq);
        }
    }

    // The CPU reference holds at most 2^8 contexts and rejects more even when
    // no LIT model is built at all.
    {
        const ModelJob job{all, {}, 9, false};
        REQUIRE_EQ(cuda->build_models(job, cuda_tables, cuda_lit).status, Status::kInvalid);
        REQUIRE_EQ(cpu->build_models(job, cpu_tables, cpu_lit).status, Status::kInvalid);
    }
}

TEST(cuda_rans_encode_payload_matches_cpu) {
    if (!require_gpu(__func__)) {
        return;
    }
    const std::unique_ptr<digamma::codec::dglz2::Backend> backend =
        digamma::cuda::make_cuda_entropy_backend();
    REQUIRE(backend != nullptr);

    for (const dglz2_test::Corpus& corpus : dglz2_test::corpora()) {
        for (const Config& config : configs_for(corpus.data.size())) {
            const auto cpu = digamma::codec::dglz2::compress(corpus.data, config);
            REQUIRE_EQ(cpu.status, Status::kOk);
            const auto gpu =
                digamma::codec::dglz2::compress(corpus.data, config, backend.get());
            REQUIRE_EQ(gpu.status, Status::kOk);
            // Byte-identical: same tokens, same tables, same frames.
            REQUIRE(gpu.bytes == cpu.bytes);
        }
    }
    const digamma::codec::dglz2::Metrics metrics = backend->take_metrics();
    REQUIRE(metrics.model_calls > 0);
    REQUIRE(metrics.accelerated_calls > 0);
}

TEST(cuda_rans_encode_decode_roundtrip) {
    if (!require_gpu(__func__)) {
        return;
    }
    const std::unique_ptr<digamma::codec::dglz2::Backend> encoder =
        digamma::cuda::make_cuda_entropy_backend();
    const std::unique_ptr<digamma::codec::dglz2::BlockBackend> decoder =
        digamma::cuda::make_cuda_block_backend();
    REQUIRE(encoder != nullptr);
    REQUIRE(decoder != nullptr);

    for (const dglz2_test::Corpus& corpus : dglz2_test::corpora()) {
        for (const Config& config : configs_for(corpus.data.size())) {
            const auto payload = digamma::codec::dglz2::compress(corpus.data, config,
                                                                encoder.get());
            REQUIRE_EQ(payload.status, Status::kOk);

            std::vector<std::byte> out(corpus.data.size());
            std::array<Status, 1> statuses{Status::kInvalid};
            const BlockDecodeJob job{payload.bytes, size32(corpus.data), kMaxBlockSize,
                                     params_of(config), 0};
            REQUIRE_EQ(decoder->decode(std::span<const BlockDecodeJob>(&job, 1), out, statuses),
                       BackendError::kOk);
            REQUIRE_EQ(statuses[0], Status::kOk);
            REQUIRE(out == corpus.data);
        }
    }
}

TEST(cuda_rans_encode_batch_blocks) {
    if (!require_gpu(__func__)) {
        return;
    }
    // Several blocks through one backend instance, payloads kept at once.
    const std::unique_ptr<digamma::codec::dglz2::Backend> backend =
        digamma::cuda::make_cuda_entropy_backend();
    const std::vector<dglz2_test::Corpus> corpora = dglz2_test::corpora();
    std::vector<std::vector<std::byte>> payloads;
    for (const std::size_t index : {std::size_t{1}, std::size_t{2}, std::size_t{7},
                                   std::size_t{8}}) {
        Config config;
        config.lit_ctx_bits = 3;
        config.adaptive = false;
        const auto cpu = digamma::codec::dglz2::compress(corpora[index].data, config);
        REQUIRE_EQ(cpu.status, Status::kOk);
        const auto gpu =
            digamma::codec::dglz2::compress(corpora[index].data, config, backend.get());
        REQUIRE_EQ(gpu.status, Status::kOk);
        REQUIRE(gpu.bytes == cpu.bytes);
        payloads.push_back(gpu.bytes);
    }
    REQUIRE_EQ(payloads.size(), std::size_t{4});
    REQUIRE(backend->take_metrics().model_calls >= 4);
}
