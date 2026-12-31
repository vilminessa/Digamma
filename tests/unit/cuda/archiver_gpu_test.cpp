// GPU decode wired into the archiver: archives written by the CPU are
// extracted and verified with --device=0, the DGLZ2 block backend is selected
// through the codec registry, and the resource edge cases behave.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "codec_registry.hpp"  // private core registry: the archiver decode path
#include "cuda_test_util.hpp"
#include "dglz2_test_support.hpp"
#include "digamma/codec/dglz2/backend.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"
#include "digamma/core/reader.hpp"
#include "digamma/core/writer.hpp"
#include "digamma/format/constants.hpp"
#include "digamma/cuda/dglz2_block_backend.hpp"
#include "temp_dir.hpp"
#include "test.hpp"

namespace {

using digamma::core::CoreError;
using digamma::core::ExtractOptions;
using digamma::core::ResourceLimits;
using digamma::core::TestOptions;

bool require_gpu(const char* name) {
    return digamma::cuda::test::require_device(name);
}

std::vector<std::byte> read_file(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    REQUIRE(stream.good());
    std::vector<std::byte> bytes;
    char buffer[4096];
    while (stream.good()) {
        stream.read(buffer, sizeof(buffer));
        const std::streamsize count = stream.gcount();
        for (std::streamsize index = 0; index < count; ++index) {
            bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(buffer[index])));
        }
    }
    return bytes;
}

void write_file(const std::filesystem::path& path, std::span<const std::byte> data) {
    std::ofstream stream(path, std::ios::binary);
    REQUIRE(stream.good());
    stream.write(reinterpret_cast<const char*>(data.data()),
                 static_cast<std::streamsize>(data.size()));
}

// One archive with two files (text and incompressible noise). It is larger
// than the DGLZ accelerator thresholds (512 KiB payload, 1 MiB raw) so the
// CUDA entropy backend is actually tried.
struct Archive {
    std::filesystem::path path;
    std::array<std::filesystem::path, 2> names;
};

// Writes the archive with an explicit codec; empty codec keeps the product
// default (DGLZ2). The rANS-path tests pass kCodecDglz so the DGLZ v1 blocks
// actually exercise the rANS backend.
void build_archive(const std::filesystem::path& root, Archive& archive,
                    std::optional<std::uint16_t> codec = digamma::format::kCodecDglz) {
    const std::vector<std::byte> text = dglz2_test::text_bytes(2u << 20);
    const std::vector<std::byte> noise = dglz2_test::random_bytes(1536 * 1024, 7);
    write_file(root / "text.txt", text);
    write_file(root / "noise.bin", noise);
    const std::array<std::filesystem::path, 2> items{root / "text.txt", root / "noise.bin"};
    archive.names = {std::filesystem::path("text.txt"), std::filesystem::path("noise.bin")};
    archive.path = root / "archive.v6";
    digamma::core::AddOptions options;
    options.codec = codec;
    REQUIRE(digamma::core::create_archive(archive.path, items, options).ok());
}

}  // namespace

TEST(cuda_archiver_extracts_and_tests_on_gpu) {
    if (!require_gpu(__func__)) {
        return;
    }
    digamma::test::TempDir dir;
    Archive archive;
    build_archive(dir.path(), archive);

    // CPU reference report.
    const auto cpu_report = digamma::core::test_archive_report(archive.path);
    REQUIRE(cpu_report.ok());
    REQUIRE(cpu_report.value().blocks_checked > 0);

    // The same archive verified through --device=0.
    TestOptions gpu_options;
    gpu_options.resources.device = 0;
    const auto gpu_report = digamma::core::test_archive_report(archive.path, gpu_options);
    REQUIRE(gpu_report.ok());
    REQUIRE_EQ(gpu_report.value().blocks_checked, cpu_report.value().blocks_checked);
    REQUIRE_EQ(gpu_report.value().bytes_checked, cpu_report.value().bytes_checked);
    // The archive was written with DGLZ v1, so the DGLZ2 block backend is not
    // involved and the CUDA rANS backend was selected and did the entropy work.
    REQUIRE_EQ(gpu_report.value().rans_backend, std::string("cuda"));
    REQUIRE(gpu_report.value().rans_accelerated_calls > 0);
    REQUIRE(gpu_report.value().vram_budget_bytes > 0);

    // Extract both ways; the GPU output must be identical.
    ExtractOptions cpu_extract;
    cpu_extract.out_dir = dir.path() / "cpu";
    REQUIRE(digamma::core::extract_archive(archive.path, cpu_extract).ok());
    ExtractOptions gpu_extract;
    gpu_extract.out_dir = dir.path() / "gpu";
    gpu_extract.resources.device = 0;
    REQUIRE(digamma::core::extract_archive(archive.path, gpu_extract).ok());
    for (const std::filesystem::path& name : archive.names) {
        const std::vector<std::byte> cpu = read_file(cpu_extract.out_dir / name);
        const std::vector<std::byte> gpu = read_file(gpu_extract.out_dir / name);
        REQUIRE(gpu == cpu);
        REQUIRE(gpu == read_file(dir.path() / name));
    }
}

TEST(cuda_archiver_default_codec_uses_dglz2_block_backend) {
    if (!require_gpu(__func__)) {
        return;
    }
    digamma::test::TempDir dir;
    Archive archive;
    // Pass an empty codec so the writer's default (DGLZ2, 0x11) is used.
    build_archive(dir.path(), archive, std::nullopt);

    TestOptions gpu_options;
    gpu_options.resources.device = 0;
    const auto gpu_report = digamma::core::test_archive_report(archive.path, gpu_options);
    REQUIRE(gpu_report.ok());
    REQUIRE(gpu_report.value().blocks_checked > 0);
    // DGLZ2 blocks are decoded through the CUDA block backend, not rANS v1.
    REQUIRE_EQ(gpu_report.value().dglz2_backend, std::string("cuda"));
    REQUIRE(gpu_report.value().dglz2_accelerated_blocks > 0);
    REQUIRE_EQ(gpu_report.value().rans_accelerated_calls, std::uint64_t{0});
    REQUIRE(gpu_report.value().vram_budget_bytes > 0);
}

TEST(cuda_archiver_parallel_extract_is_thread_safe) {
    if (!require_gpu(__func__)) {
        return;
    }
    digamma::test::TempDir dir;
    // More than 1 MiB of data and 256 KiB blocks: several DGLZ2 blocks are
    // decoded concurrently through the one shared CUDA block backend instance.
    const std::vector<std::byte> text = dglz2_test::text_bytes(2u << 20);
    const std::vector<std::byte> noise = dglz2_test::random_bytes(512 * 1024, 11);
    write_file(dir.path() / "text.txt", text);
    write_file(dir.path() / "noise.bin", noise);
    const std::array<std::filesystem::path, 2> items{dir.path() / "text.txt",
                                                     dir.path() / "noise.bin"};
    const std::filesystem::path archive = dir.path() / "parallel.v6";
    digamma::core::AddOptions add;
    add.block_size = 256u * 1024u;  // force several blocks
    REQUIRE(digamma::core::create_archive(archive, items, add).ok());
    const auto info = digamma::core::inspect_archive(archive);
    REQUIRE(info.ok());
    REQUIRE(info.value().block_count > 1);

    ExtractOptions cpu;
    cpu.out_dir = dir.path() / "cpu";
    REQUIRE(digamma::core::extract_archive(archive, cpu).ok());

    for (int iteration = 0; iteration < 3; ++iteration) {
        ExtractOptions gpu;
        gpu.out_dir = dir.path() / ("gpu" + std::to_string(iteration));
        gpu.threads = 4;
        gpu.resources.device = 0;
        REQUIRE(digamma::core::extract_archive(archive, gpu).ok());
        REQUIRE(read_file(gpu.out_dir / "text.txt") == text);
        REQUIRE(read_file(gpu.out_dir / "noise.bin") == noise);
        REQUIRE(read_file(gpu.out_dir / "text.txt") == read_file(cpu.out_dir / "text.txt"));
        REQUIRE(read_file(gpu.out_dir / "noise.bin") == read_file(cpu.out_dir / "noise.bin"));
    }
}

TEST(cuda_archiver_rejects_missing_device) {
    if (!require_gpu(__func__)) {
        return;
    }
    digamma::test::TempDir dir;
    Archive archive;
    build_archive(dir.path(), archive);
    TestOptions options;
    options.resources.device = 1000;  // does not exist
    const auto report = digamma::core::test_archive_report(archive.path, options);
    REQUIRE(!report.ok());
    // The resource layer maps an unavailable device to kInvalidArgument.
    REQUIRE_EQ(report.error(), CoreError::kInvalidArgument);
}

TEST(cuda_archiver_small_vram_budget_stays_correct) {
    if (!require_gpu(__func__)) {
        return;
    }
    digamma::test::TempDir dir;
    Archive archive;
    build_archive(dir.path(), archive);
    const auto cpu_report = digamma::core::test_archive_report(archive.path);
    REQUIRE(cpu_report.ok());

    TestOptions options;
    options.resources.device = 0;
    options.resources.vram_bytes = 1u << 20;  // 1 MiB: most rANS jobs do not fit
    const auto report = digamma::core::test_archive_report(archive.path, options);
    REQUIRE(report.ok());
    // --gpu-max-memory reached the backend as the resolved VRAM budget.
    REQUIRE_EQ(report.value().vram_budget_bytes, std::uint64_t{1u << 20});
    REQUIRE_EQ(report.value().blocks_checked, cpu_report.value().blocks_checked);
    std::printf("[ INFO ] 1 MiB VRAM budget: rans %s with %llu accelerated call(s)\n",
                report.value().rans_backend.c_str(),
                static_cast<unsigned long long>(report.value().rans_accelerated_calls));
}

TEST(cuda_registry_dglz2_uses_block_backend) {
    if (!require_gpu(__func__)) {
        return;
    }
    using digamma::codec::dglz2::Config;
    using digamma::codec::dglz2::kCodecDglz2;

    const std::vector<dglz2_test::Corpus> corpora = dglz2_test::corpora();
    // A representative subset: the registry path, not the codec matrix.
    const std::array<std::size_t, 3> picks{1, 2, 7};  // text, json, mixed
    std::uint64_t accelerated = 0;
    for (const std::size_t pick : picks) {
        const dglz2_test::Corpus& corpus = corpora[pick];
        for (const std::uint8_t lit : {std::uint8_t{0}, std::uint8_t{3}}) {
            for (const bool adaptive : {false, true}) {
                Config config;
                config.lit_ctx_bits = lit;
                config.adaptive = adaptive;
                const auto payload = digamma::codec::dglz2::compress(corpus.data, config);
                REQUIRE_EQ(payload.status, digamma::codec::dglz2::Status::kOk);

                std::vector<std::byte> param_bytes;
                REQUIRE_EQ(digamma::codec::dglz2::encode_params(
                               digamma::codec::dglz2::params_of(config), param_bytes),
                           digamma::codec::dglz2::Status::kOk);
                digamma::core::detail::CodecTable table;
                table.entries.push_back(
                    {kCodecDglz2, "dglz2", std::move(param_bytes)});

                const std::unique_ptr<digamma::codec::dglz2::BlockBackend> backend =
                    digamma::cuda::make_cuda_block_backend();
                REQUIRE(backend != nullptr);
                digamma::core::detail::CodecContext context;
                context.dglz2_backend = backend.get();

                std::vector<std::byte> out;
                const digamma::core::Status status = digamma::core::detail::decompress_codec(
                    kCodecDglz2, payload.bytes,
                    static_cast<std::uint32_t>(corpus.data.size()), table, out, context);
                REQUIRE(status.ok());
                REQUIRE(out == corpus.data);
                accelerated += backend->take_metrics().accelerated_blocks;
            }
        }
    }
    REQUIRE(accelerated > 0);
}
