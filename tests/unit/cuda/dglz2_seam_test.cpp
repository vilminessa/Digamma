// DGLZ2 entropy seam on the GPU: a CPU-compressed block decoded through the
// CUDA backend must match the CPU result, and the CUDA encoder must produce the
// same payload as the CPU one.

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <vector>

#include "cuda_test_util.hpp"
#include "dglz2_test_support.hpp"
#include "digamma/codec/detail/rans/model.hpp"
#include "digamma/codec/dglz2/backend.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"
#include "digamma/cuda/dglz2_backend.hpp"
#include "test.hpp"

namespace {

using digamma::codec::dglz2::BackendError;
using digamma::codec::dglz2::Config;
using digamma::codec::dglz2::ContextModel;
using digamma::codec::dglz2::DecodeFrameJob;
using digamma::codec::dglz2::DecodeJob;
using digamma::codec::dglz2::kMaxBlockSize;
using digamma::codec::dglz2::LitTables;
using digamma::codec::dglz2::ModelJob;
using digamma::codec::dglz2::params_of;
using digamma::codec::dglz2::Status;
using digamma::codec::rans::FrequencyTable;

bool require_gpu(const char* name) {
    return digamma::cuda::test::require_device(name);
}

// The parameter matrix of the agreed test plan: lit_ctx_bits 0..3, adaptive
// on/off, lanes 1/8/32, segment_shift 0/16. The 4 MiB corpus would make a full
// cross product very slow, so blocks above 256 KiB use two representative
// configurations instead (the LIT path itself is covered by the smaller ones).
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

std::uint32_t size32(std::span<const std::byte> data) {
    return static_cast<std::uint32_t>(data.size());
}

void store_u32(std::vector<std::byte>& data, std::size_t offset, std::uint32_t value) {
    for (int index = 0; index < 4; ++index) {
        data[offset + index] = static_cast<std::byte>((value >> (8 * index)) & 0xFFu);
    }
}

// A serialised frame of `raw_size` symbols with in-range states but empty lane
// regions: the decoder runs dry on its first renormalisation (truncated).
std::vector<std::byte> truncated_frame(std::uint32_t raw_size, std::uint32_t lanes) {
    std::vector<std::byte> frame(4 + 8 * static_cast<std::size_t>(lanes));
    store_u32(frame, 0, raw_size);
    for (std::uint32_t lane = 0; lane < lanes; ++lane) {
        store_u32(frame, 4 + 4 * lane, 1u << 23);       // state = L
        store_u32(frame, 4 + 4 * lanes + 4 * lane, 0);  // empty lane region
    }
    return frame;
}

}  // namespace

TEST(cuda_dglz2_backend_decodes_cpu_payloads) {
    if (!require_gpu(__func__)) {
        return;
    }
    const std::unique_ptr<digamma::codec::dglz2::Backend> backend =
        digamma::cuda::make_cuda_entropy_backend();
    REQUIRE(backend != nullptr);

    for (const dglz2_test::Corpus& corpus : dglz2_test::corpora()) {
        for (const Config& config : configs_for(corpus.data.size())) {
            const auto payload = digamma::codec::dglz2::compress(corpus.data, config);
            REQUIRE_EQ(payload.status, Status::kOk);
            const auto params = params_of(config);

            const auto expected = digamma::codec::dglz2::decompress(
                payload.bytes, size32(corpus.data), params);
            REQUIRE_EQ(expected.status, Status::kOk);
            REQUIRE(expected.bytes == corpus.data);

            const auto gpu = digamma::codec::dglz2::decompress(
                payload.bytes, size32(corpus.data), params, kMaxBlockSize, backend.get());
            REQUIRE_EQ(gpu.status, Status::kOk);
            REQUIRE(gpu.bytes == expected.bytes);
        }
    }
    const digamma::codec::dglz2::Metrics metrics = backend->take_metrics();
    REQUIRE(metrics.calls > 0);
    REQUIRE(metrics.accelerated_calls > 0);
}

TEST(cuda_dglz2_backend_sparse_tables_match_cpu) {
    if (!require_gpu(__func__)) {
        return;
    }
    // v3 sparse tables are a payload-layout detail: the seam hands the GPU dense
    // FrequencyTables, so the CUDA payload must stay byte-identical.
    const std::unique_ptr<digamma::codec::dglz2::Backend> backend =
        digamma::cuda::make_cuda_entropy_backend();
    REQUIRE(backend != nullptr);

    Config config;
    config.lit_ctx_bits = 3;
    config.adaptive = false;   // force the LIT context model
    config.sparse_tables = true;
    std::uint64_t cases = 0;
    for (const dglz2_test::Corpus& corpus : dglz2_test::corpora()) {
        if (corpus.data.size() > (256u << 10)) {
            continue;  // the 4 MiB corpus is for throughput
        }
        const auto direct = digamma::codec::dglz2::compress(corpus.data, config);
        REQUIRE_EQ(direct.status, Status::kOk);
        // The block really stores its tables in the sparse form.
        REQUIRE((dglz2_test::layout_of(direct.bytes).header_flags &
                 digamma::codec::dglz2::kHdrFlagSparseTables) != 0);
        const auto seamed =
            digamma::codec::dglz2::compress(corpus.data, config, backend.get());
        REQUIRE_EQ(seamed.status, Status::kOk);
        REQUIRE(seamed.bytes == direct.bytes);
        // Per case, not aggregated: one encode per corpus must run on the GPU
        // (a decline would show as accelerated_calls < calls).
        const digamma::codec::dglz2::Metrics metrics = backend->take_metrics();
        REQUIRE(metrics.calls > 0);
        REQUIRE_EQ(metrics.accelerated_calls, metrics.calls);
        // The sparse payload still decodes to the input.
        const auto decoded =
            digamma::codec::dglz2::decompress(seamed.bytes, size32(corpus.data), params_of(config));
        REQUIRE_EQ(decoded.status, Status::kOk);
        REQUIRE(decoded.bytes == corpus.data);
        ++cases;
    }
    std::printf("[ INFO ] sparse-table backend payload parity: %llu case(s)\n",
                static_cast<unsigned long long>(cases));
}

TEST(cuda_dglz2_backend_declines_high_order_contexts) {
    if (!require_gpu(__func__)) {
        return;
    }
    // 16 LIT contexts (lit_ctx_bits 4) would need 48 KiB of shared memory per
    // CTA in the LIT kernels (one CTA per SM), so the backend declines and the
    // codec finishes the block on the CPU: the payload stays the CPU one.
    const std::unique_ptr<digamma::codec::dglz2::Backend> backend =
        digamma::cuda::make_cuda_entropy_backend();
    REQUIRE(backend != nullptr);

    Config config;
    config.lit_ctx_bits = 4;
    config.adaptive = false;  // force the LIT context model on
    for (const dglz2_test::Corpus& corpus : dglz2_test::corpora()) {
        if (corpus.data.size() > (256u << 10)) {
            continue;
        }
        const auto direct = digamma::codec::dglz2::compress(corpus.data, config);
        REQUIRE_EQ(direct.status, Status::kOk);
        const auto seamed =
            digamma::codec::dglz2::compress(corpus.data, config, backend.get());
        REQUIRE_EQ(seamed.status, Status::kOk);
        REQUIRE(seamed.bytes == direct.bytes);
        // Decode goes through the same decline: the CPU decoder reconstructs it.
        const auto decoded = digamma::codec::dglz2::decompress(
            direct.bytes, size32(corpus.data), params_of(config), kMaxBlockSize, backend.get());
        REQUIRE_EQ(decoded.status, Status::kOk);
        REQUIRE(decoded.bytes == corpus.data);
    }
    // Directly on the model stage: 16 LIT contexts (ctx_bits 4) do not fit the
    // kernels' shared memory, so build_models declines instead of launching a
    // kernel that would write past shared[8][256].
    {
        std::vector<std::vector<std::byte>> streams(8);
        streams[0] = std::vector<std::byte>(64, std::byte{1});
        std::array<FrequencyTable, 8> tables{};
        LitTables lit{};
        const ModelJob job{streams, {}, 4, true};
        REQUIRE_EQ(backend->build_models(job, tables, lit).error, BackendError::kDeclined);
    }
    const digamma::codec::dglz2::Metrics metrics = backend->take_metrics();
    REQUIRE(metrics.calls > 0);
    // Every LIT job of these blocks was declined: the CPU did the work.
    REQUIRE_EQ(metrics.accelerated_calls, std::uint64_t{0});
}

TEST(cuda_dglz2_backend_zero_budget_falls_back) {
    if (!require_gpu(__func__)) {
        return;
    }
    // Zero is "no VRAM", not "unlimited": the backend declines and the codec
    // falls back to the CPU, so the result stays correct but is not accelerated.
    const std::unique_ptr<digamma::codec::dglz2::Backend> backend =
        digamma::cuda::make_cuda_entropy_backend(0);
    REQUIRE(backend != nullptr);
    const std::vector<std::byte> data = dglz2_test::text_bytes(5000);
    const auto payload = digamma::codec::dglz2::compress(data, Config{});
    REQUIRE_EQ(payload.status, Status::kOk);
    const auto decoded = digamma::codec::dglz2::decompress(
        payload.bytes, size32(data), params_of(Config{}), kMaxBlockSize, backend.get());
    REQUIRE_EQ(decoded.status, Status::kOk);
    REQUIRE(decoded.bytes == data);
    const digamma::codec::dglz2::Metrics metrics = backend->take_metrics();
    REQUIRE(metrics.calls > 0);
    REQUIRE_EQ(metrics.accelerated_calls, std::uint64_t{0});
}

TEST(cuda_dglz2_backend_encodes_cpu_identical_payloads) {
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
            // The whole payload is byte-identical: same LZ parse, same tables,
            // same frames.
            REQUIRE(gpu.bytes == cpu.bytes);

            // And the GPU payload still decompresses to the input.
            const auto decoded = digamma::codec::dglz2::decompress(
                gpu.bytes, size32(corpus.data), params_of(config));
            REQUIRE_EQ(decoded.status, Status::kOk);
            REQUIRE(decoded.bytes == corpus.data);
        }
    }
    const digamma::codec::dglz2::Metrics metrics = backend->take_metrics();
    REQUIRE(metrics.calls > 0);
    REQUIRE(metrics.accelerated_calls > 0);
}

TEST(cuda_dglz2_backend_first_failed_across_groups) {
    if (!require_gpu(__func__)) {
        return;
    }
    const std::unique_ptr<digamma::codec::dglz2::Backend> gpu =
        digamma::cuda::make_cuda_entropy_backend();
    const std::unique_ptr<digamma::codec::dglz2::Backend> cpu =
        digamma::codec::dglz2::make_cpu_entropy_backend();
    REQUIRE(gpu != nullptr);
    REQUIRE(cpu != nullptr);

    FrequencyTable uniform{};
    uniform.freq.fill(16);
    digamma::codec::rans::build_cum(uniform.freq, uniform.cum);
    FrequencyTable broken = uniform;
    broken.freq[0] = 17;  // sum 4097: the plain rANS host validation rejects it
    digamma::codec::rans::build_cum(broken.freq, broken.cum);
    const std::array<std::uint8_t, 1> presence{1};
    const std::array<FrequencyTable, 1> lit_tables{uniform};
    const ContextModel context{0, presence, lit_tables};
    const std::vector<std::byte> lit_frame = truncated_frame(8, 1);
    const std::vector<std::byte> plain_frame = truncated_frame(8, 1);

    // Frame 0 is LIT and truncates; frame 1 is plain and its table is broken:
    // the reported status must be frame 0's, not the plain group's kInvalid.
    {
        const std::array<FrequencyTable, 2> tables{uniform, broken};
        std::array<DecodeFrameJob, 2> frames;
        frames[0].context = &context;
        frames[0].raw_size = 8;
        frames[0].out_offset = 0;
        frames[0].frame = lit_frame;
        frames[1].table_index = 1;
        frames[1].raw_size = 8;
        frames[1].out_offset = 8;
        frames[1].frame = plain_frame;
        const DecodeJob job{1, tables, frames, 16};

        std::vector<std::byte> cpu_out(16);
        REQUIRE_EQ(cpu->decode(job, cpu_out).status, Status::kTruncated);
        std::vector<std::byte> gpu_out(16);
        const auto result = gpu->decode(job, gpu_out);
        REQUIRE_EQ(result.error, BackendError::kOk);
        REQUIRE_EQ(result.status, Status::kTruncated);
    }

    // The other way around: plain frame 0 truncates while the LIT model is
    // inconsistent (cum does not match freq), which the CPU rejects as invalid.
    {
        FrequencyTable inconsistent = uniform;
        inconsistent.cum[0] = 1;
        const std::array<FrequencyTable, 1> inconsistent_tables{inconsistent};
        const ContextModel bad_context{0, presence, inconsistent_tables};
        const std::array<FrequencyTable, 1> tables{uniform};
        std::array<DecodeFrameJob, 2> frames;
        frames[0].table_index = 0;
        frames[0].raw_size = 8;
        frames[0].out_offset = 0;
        frames[0].frame = plain_frame;
        frames[1].context = &bad_context;
        frames[1].raw_size = 8;
        frames[1].out_offset = 8;
        frames[1].frame = lit_frame;
        const DecodeJob job{1, tables, frames, 16};

        std::vector<std::byte> cpu_out(16);
        REQUIRE_EQ(cpu->decode(job, cpu_out).status, Status::kTruncated);
        std::vector<std::byte> gpu_out(16);
        const auto result = gpu->decode(job, gpu_out);
        REQUIRE_EQ(result.error, BackendError::kOk);
        REQUIRE_EQ(result.status, Status::kTruncated);
    }
}

TEST(cuda_dglz2_backend_rejects_inconsistent_lit_cum) {
    if (!require_gpu(__func__)) {
        return;
    }
    const std::unique_ptr<digamma::codec::dglz2::Backend> gpu =
        digamma::cuda::make_cuda_entropy_backend();
    REQUIRE(gpu != nullptr);

    // The GPU kernels trust the packed cum, so a table whose cum is not the
    // prefix sum of freq must be rejected before packing. (The CPU reference
    // rebuilds cum from freq in expand_context, so it repairs the table; the
    // GPU seam is stricter by design.)
    FrequencyTable uniform{};
    uniform.freq.fill(16);
    digamma::codec::rans::build_cum(uniform.freq, uniform.cum);
    FrequencyTable inconsistent = uniform;
    inconsistent.cum[0] = 1;
    const std::array<std::uint8_t, 1> presence{1};
    const std::array<FrequencyTable, 1> tables{inconsistent};
    const ContextModel context{0, presence, tables};
    DecodeFrameJob item;
    item.context = &context;
    item.raw_size = 8;
    item.out_offset = 0;
    item.frame = truncated_frame(8, 1);
    const DecodeJob job{1, {}, std::span<const DecodeFrameJob>(&item, 1), 8};

    std::vector<std::byte> gpu_out(8);
    const auto result = gpu->decode(job, gpu_out);
    REQUIRE_EQ(result.error, BackendError::kOk);
    REQUIRE_EQ(result.status, Status::kInvalid);
}
