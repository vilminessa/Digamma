// GPU LIT rANS encode checked bit-for-bit against the CPU encoder
// (digamma::codec::dglz2::encode_lit), plus GPU encode -> CPU decode.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "rans_lit_test_util.hpp"

using namespace lit_test;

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
