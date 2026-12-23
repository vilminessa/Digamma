// GPU LIT rANS encode checked bit-for-bit against the CPU encoder
// (digamma::codec::dglz2::encode_lit), plus GPU encode -> CPU decode.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <vector>

#include "rans_lit_test_util.hpp"

using namespace lit_test;

using digamma::cuda::RansDecodeLitInput;
using digamma::cuda::RansEncodeLitInput;
using digamma::cuda::Stream;

namespace {

constexpr std::array<std::uint32_t, 8> kLanes{1, 2, 3, 5, 8, 16, 31, 32};

// Sizes of the agreed matrix (0 and duplicates removed).
std::vector<std::size_t> sizes_for(std::uint32_t lanes) {
    std::vector<std::size_t> sizes{1,
                                  lanes > 1 ? static_cast<std::size_t>(lanes - 1) : 0,
                                  lanes,
                                  static_cast<std::size_t>(lanes) + 1,
                                  1000,
                                  64 * 1024,
                                  1u << 20};
    sizes.erase(std::remove(sizes.begin(), sizes.end(), 0), sizes.end());
    std::sort(sizes.begin(), sizes.end());
    sizes.erase(std::unique(sizes.begin(), sizes.end()), sizes.end());
    return sizes;
}

// One full differential check: the GPU frame must be byte-identical to the
// CPU frame, and the CPU decoder must reconstruct the input from it.
void check_encode_matches_cpu(const LitModel& model, std::span<const std::byte> data,
                              std::uint32_t lanes, bool decode_back) {
    const PackedLitModel packed = pack_model(model);
    const EncodedFrame cpu = encode_frame_lit(data, model, lanes);
    const std::vector<std::byte> gpu = gpu_encode_lit(packed, data, lanes);
    REQUIRE_EQ(gpu.size(), cpu.bytes.size());
    REQUIRE(std::equal(gpu.begin(), gpu.end(), cpu.bytes.begin()));

    if (decode_back) {
        EncodedFrame frame;
        frame.bytes = gpu;
        frame.lanes = lanes;
        frame.raw_size = static_cast<std::uint32_t>(data.size());
        const CpuDecode decoded = cpu_decode_lit(frame, model);
        REQUIRE_EQ(decoded.status, Status::kOk);
        REQUIRE(decoded.output == std::vector<std::byte>(data.begin(), data.end()));
    }
}

}  // namespace

TEST(cuda_rans_encode_lit_matches_cpu) {
    if (!require_gpu(__func__)) {
        return;
    }
    for (std::uint8_t ctx_bits = 0; ctx_bits <= 3; ++ctx_bits) {
        const std::uint8_t full = presence_of(1u << ctx_bits);
        for (const TableKind table :
             {TableKind::kUniform, TableKind::kSingle, TableKind::kSkewed}) {
            const LitModel model = make_lit_model(ctx_bits, full, table);
            for (const std::uint32_t lanes : kLanes) {
                for (const std::size_t size : sizes_for(lanes)) {
                    for (const DataKind kind : {DataKind::kRandom, DataKind::kText,
                                                DataKind::kZeros, DataKind::kMixed}) {
                        std::vector<std::byte> data = rans_test::make_data(
                            kind, size,
                            static_cast<std::uint32_t>(size * 7 + lanes + ctx_bits));
                        if (table == TableKind::kSingle) {
                            // Only symbol 0 has a frequency, so the data must be zero.
                            std::fill(data.begin(), data.end(), std::byte{0});
                        }
                        // Decoding back the big frames doubles the CPU cost;
                        // byte parity is checked for every size.
                        check_encode_matches_cpu(model, data, lanes, size <= 64 * 1024);
                    }
                }
            }
        }
    }
}

TEST(cuda_rans_encode_lit_presence) {
    if (!require_gpu(__func__)) {
        return;
    }
    // One to 2^k contexts, with the tables of exactly the used contexts.
    for (std::uint8_t ctx_bits = 0; ctx_bits <= 3; ++ctx_bits) {
        const std::uint32_t context_count = 1u << ctx_bits;
        for (std::uint32_t contexts = 1; contexts <= context_count; ++contexts) {
            const LitModel model =
                make_lit_model(ctx_bits, presence_of(contexts), TableKind::kUniform);
            for (const std::uint32_t lanes : {1u, 8u, 32u}) {
                for (const std::size_t size : {std::size_t{1}, std::size_t{1000},
                                              std::size_t{64 * 1024}}) {
                    const std::vector<std::byte> data = make_context_data(
                        ctx_bits, contexts, size,
                        static_cast<std::uint32_t>(contexts * 101 + size));
                    check_encode_matches_cpu(model, data, lanes, true);
                }
            }
        }
    }
}

TEST(cuda_rans_encode_lit_rejects_missing_context) {
    if (!require_gpu(__func__)) {
        return;
    }
    // Data that reaches contexts beyond 0 while the model only has context 0:
    // the CPU encoder returns kInvalid and the GPU path kInvalidArgument.
    const LitModel model = make_lit_model(3, presence_of(1), TableKind::kUniform);
    const std::vector<std::byte> data = rans_test::make_data(DataKind::kRandom, 1000, 3);

    EncoderOutput unused;
    REQUIRE_EQ(digamma::codec::dglz2::encode_lit(data, model, encode_models_of(model),
                                                 kDefaultParams, 8, unused),
               Status::kInvalid);

    const PackedLitModel packed = pack_model(model);
    digamma::cuda::RansEncodeLitInput input;
    input.symbols = data;
    std::vector<std::byte> payload(lit_slot_capacity(8, data.size()));
    auto stream = digamma::cuda::Stream::create();
    REQUIRE(stream.ok());
    const auto result = digamma::cuda::rans_encode_lit_frames(
        packed.model, 8, std::span<const digamma::cuda::RansEncodeLitInput>(&input, 1), payload,
        stream.value());
    REQUIRE(!result.ok());
    REQUIRE_EQ(result.error(), digamma::core::ResourceError::kInvalidArgument);
}

TEST(cuda_rans_encode_lit_rejects_zero_frequency) {
    if (!require_gpu(__func__)) {
        return;
    }
    LitModel model = make_lit_model(2, presence_of(4), TableKind::kUniform);
    model.tables[0].freq[1] = 0;
    model.tables[0].freq[2] += 16;  // keep the sum at 4096
    digamma::codec::rans::build_cum(model.tables[0].freq, model.tables[0].cum);

    std::vector<std::byte> data = rans_test::make_data(DataKind::kRandom, 1000, 9);
    data[0] = std::byte{1};  // context 0, symbol 1: no frequency

    EncoderOutput unused;
    REQUIRE_EQ(digamma::codec::dglz2::encode_lit(data, model, encode_models_of(model),
                                                 kDefaultParams, 8, unused),
               Status::kInvalid);

    const PackedLitModel packed = pack_model(model);
    digamma::cuda::RansEncodeLitInput input;
    input.symbols = data;
    std::vector<std::byte> payload(lit_slot_capacity(8, data.size()));
    auto stream = digamma::cuda::Stream::create();
    REQUIRE(stream.ok());
    const auto result = digamma::cuda::rans_encode_lit_frames(
        packed.model, 8, std::span<const digamma::cuda::RansEncodeLitInput>(&input, 1), payload,
        stream.value());
    REQUIRE(!result.ok());
    REQUIRE_EQ(result.error(), digamma::core::ResourceError::kInvalidArgument);
}

TEST(cuda_rans_encode_lit_deterministic) {
    if (!require_gpu(__func__)) {
        return;
    }
    const LitModel model = make_lit_model(3, presence_of(8), TableKind::kSkewed);
    const PackedLitModel packed = pack_model(model);
    const std::vector<std::byte> data = rans_test::make_data(DataKind::kMixed, 64 * 1024, 777);
    const std::vector<std::byte> first = gpu_encode_lit(packed, data, 8);
    const std::vector<std::byte> second = gpu_encode_lit(packed, data, 8);
    REQUIRE(first == second);
}

TEST(cuda_rans_lit_throughput) {
    // Not a parity test: prints the throughput of the LIT kernels so an
    // optimization can be measured. Wall clock includes the host staging.
    if (!require_gpu(__func__)) {
        return;
    }
    constexpr std::size_t frame_count = 32;
    const std::size_t frame_size = 64 * 1024;  // the DGLZ2 segment shape
    const std::size_t size = frame_count * frame_size;
    const LitModel model = make_lit_model(3, presence_of(8), TableKind::kSkewed);
    const PackedLitModel packed = pack_model(model);

    // The inputs keep spans into this buffer, so it outlives the calls.
    std::vector<std::vector<std::byte>> frame_data;
    frame_data.reserve(frame_count);
    for (std::size_t index = 0; index < frame_count; ++index) {
        frame_data.push_back(make_context_data(3, 8, frame_size,
                                               static_cast<std::uint32_t>(index + 5)));
    }

    auto stream = Stream::create();
    REQUIRE(stream.ok());

    const auto bench = [&](std::uint32_t lanes) {
        std::vector<digamma::cuda::RansEncodeLitInput> inputs;
        inputs.reserve(frame_count);
        std::uint32_t slot = 0;
        for (const std::vector<std::byte>& data : frame_data) {
            digamma::cuda::RansEncodeLitInput input;
            input.symbols = data;
            input.out_offset = slot;
            inputs.push_back(input);
            slot += static_cast<std::uint32_t>(lit_slot_capacity(lanes, frame_size));
        }

        std::vector<std::byte> payload(slot);
        const auto encode_once = [&]() {
            auto stats = digamma::cuda::rans_encode_lit_frames(packed.model, lanes, inputs,
                                                              payload, stream.value());
            REQUIRE(stats.ok());
        };
        encode_once();  // warm-up
        double encode_best = 1e9;
        for (int repeat = 0; repeat < 3; ++repeat) {
            const auto start = std::chrono::steady_clock::now();
            encode_once();
            const auto stop = std::chrono::steady_clock::now();
            encode_best = std::min(encode_best,
                                   std::chrono::duration<double>(stop - start).count());
        }

        // Decode the frames the encoder just produced (header parsed per slot).
        std::vector<digamma::cuda::RansDecodeLitInput> decode_inputs;
        decode_inputs.reserve(frame_count);
        for (std::size_t index = 0; index < frame_count; ++index) {
            const std::size_t offset = inputs[index].out_offset;
            const std::uint32_t raw = load_u32_le(payload.data() + offset);
            std::uint64_t lane_total = 0;
            for (std::uint32_t lane = 0; lane < lanes; ++lane) {
                lane_total += load_u32_le(payload.data() + offset + 4 + 4 * lanes + 4 * lane);
            }
            digamma::cuda::RansDecodeLitInput input;
            input.frame = std::span<const std::byte>(payload.data() + offset,
                                                    4 + 8 * lanes + lane_total);
            input.raw_size = raw;
            input.out_offset = static_cast<std::uint32_t>(index * frame_size);
            decode_inputs.push_back(input);
        }
        std::vector<std::byte> output(size);
        const auto decode_once = [&]() {
            auto stats = digamma::cuda::rans_decode_lit_frames(packed.model, lanes, decode_inputs,
                                                              output, stream.value());
            REQUIRE(stats.ok());
            REQUIRE_EQ(stats.value().status, digamma::cuda::RansStatus::kOk);
            // Cheap content check: every frame decodes back to its input.
            for (std::size_t index = 0; index < frame_count; ++index) {
                REQUIRE(std::equal(output.begin() + index * frame_size,
                                   output.begin() + (index + 1) * frame_size,
                                   frame_data[index].begin()));
            }
        };
        decode_once();  // warm-up
        double decode_best = 1e9;
        for (int repeat = 0; repeat < 3; ++repeat) {
            const auto start = std::chrono::steady_clock::now();
            decode_once();
            const auto stop = std::chrono::steady_clock::now();
            decode_best = std::min(decode_best,
                                   std::chrono::duration<double>(stop - start).count());
        }

        const double gib = static_cast<double>(size) / (1024.0 * 1024.0 * 1024.0);
        std::printf("[ INFO ] LIT 32x64 KiB lanes=%u: encode %.3f GiB/s (%.2f ms) | decode "
                    "%.3f GiB/s (%.2f ms)\n",
                    lanes, gib / encode_best, encode_best * 1000.0, gib / decode_best,
                    decode_best * 1000.0);
    };
    for (const std::uint32_t lanes : {1u, 8u, 32u}) {
        bench(lanes);
    }
}

TEST(cuda_rans_encode_lit_validation_errors) {
    // Argument validation runs before any CUDA call (a default Stream is the
    // null stream), so this test does not need a GPU.
    const LitModel model = make_lit_model(1, presence_of(2), TableKind::kUniform);
    const PackedLitModel packed = pack_model(model);
    const std::vector<std::byte> data = rans_test::make_data(DataKind::kRandom, 256, 5);
    digamma::cuda::Stream stream;
    std::vector<std::byte> payload(lit_slot_capacity(4, data.size()));
    digamma::cuda::RansEncodeLitInput input;
    input.symbols = data;
    input.out_offset = 0;

    const auto call = [&](const digamma::cuda::RansLitModel& lit, std::uint32_t lanes,
                          std::span<const digamma::cuda::RansEncodeLitInput> inputs,
                          std::span<std::byte> out) {
        return digamma::cuda::rans_encode_lit_frames(lit, lanes, inputs, out, stream);
    };

    // Empty batch is a successful no-op.
    REQUIRE(call(packed.model, 4, {}, {}).ok());

    digamma::cuda::RansLitModel bad = packed.model;
    bad.ctx_bits = 4;  // lit_ctx_bits <= 3
    REQUIRE_EQ(call(bad, 4, std::span<const digamma::cuda::RansEncodeLitInput>(&input, 1), payload)
                   .error(),
               digamma::core::ResourceError::kInvalidArgument);
    bad = packed.model;
    bad.presence = 0x08;  // outside 2^ctx_bits for ctx_bits = 1
    REQUIRE_EQ(call(bad, 4, std::span<const digamma::cuda::RansEncodeLitInput>(&input, 1), payload)
                   .error(),
               digamma::core::ResourceError::kInvalidArgument);
    bad = packed.model;
    bad.tables = {};  // popcount(presence) tables are required
    REQUIRE_EQ(call(bad, 4, std::span<const digamma::cuda::RansEncodeLitInput>(&input, 1), payload)
                   .error(),
               digamma::core::ResourceError::kInvalidArgument);
    std::vector<std::uint16_t> bad_sum(packed.tables);
    bad_sum[0] += 1;  // the table no longer sums to M = 4096
    bad = packed.model;
    bad.tables = bad_sum;
    REQUIRE_EQ(call(bad, 4, std::span<const digamma::cuda::RansEncodeLitInput>(&input, 1), payload)
                   .error(),
               digamma::core::ResourceError::kInvalidArgument);
    REQUIRE_EQ(call(packed.model, 0, std::span<const digamma::cuda::RansEncodeLitInput>(&input, 1),
                    payload)
                   .error(),
               digamma::core::ResourceError::kInvalidArgument);
    REQUIRE_EQ(call(packed.model, 33, std::span<const digamma::cuda::RansEncodeLitInput>(&input, 1),
                    payload)
                   .error(),
               digamma::core::ResourceError::kInvalidArgument);

    digamma::cuda::RansEncodeLitInput empty;
    REQUIRE_EQ(call(packed.model, 4, std::span<const digamma::cuda::RansEncodeLitInput>(&empty, 1),
                    payload)
                   .error(),
               digamma::core::ResourceError::kInvalidArgument);

    // The worst case needs one more byte than provided.
    std::vector<std::byte> tight(lit_slot_capacity(4, data.size()) - 1);
    REQUIRE_EQ(call(packed.model, 4, std::span<const digamma::cuda::RansEncodeLitInput>(&input, 1),
                    tight)
                   .error(),
               digamma::core::ResourceError::kInvalidArgument);

    // Two frames packed at the same slot overlap.
    digamma::cuda::RansEncodeLitInput second = input;
    second.out_offset = 0;
    const std::array<digamma::cuda::RansEncodeLitInput, 2> overlapping{input, second};
    std::vector<std::byte> doubled(2 * lit_slot_capacity(4, data.size()));
    REQUIRE_EQ(call(packed.model, 4, overlapping, doubled).error(),
               digamma::core::ResourceError::kInvalidArgument);
}
