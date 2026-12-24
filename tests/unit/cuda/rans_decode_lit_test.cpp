// GPU LIT rANS decode checked against the CPU decoder
// (digamma::codec::dglz2::decode_lit): valid frames, round-trips and the
// negative cases with status parity.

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

std::vector<std::size_t> sizes_for(std::uint32_t lanes) {
    std::vector<std::size_t> sizes{1,
                                  lanes > 1 ? static_cast<std::size_t>(lanes - 1) : 0,
                                  lanes,
                                  static_cast<std::size_t>(lanes) + 1,
                                  1000,
                                  64 * 1024};
    sizes.erase(std::remove(sizes.begin(), sizes.end(), 0), sizes.end());
    std::sort(sizes.begin(), sizes.end());
    sizes.erase(std::unique(sizes.begin(), sizes.end()), sizes.end());
    return sizes;
}

// Decodes the CPU frame of `data` on the GPU and requires the input back.
void check_decode_matches_cpu(const LitModel& model, std::span<const std::byte> data,
                              std::uint32_t lanes) {
    const PackedLitModel packed = pack_model(model);
    const EncodedFrame frame = encode_frame_lit(data, model, lanes);
    const CpuDecode cpu = cpu_decode_lit(frame, model);
    REQUIRE_EQ(cpu.status, Status::kOk);

    const GpuLitDecode gpu =
        gpu_decode_lit(packed, frame.bytes, frame.raw_size, lanes, data.size());
    REQUIRE_EQ(gpu.error, digamma::core::ResourceError::kOk);
    REQUIRE_EQ(gpu.stats.status, digamma::cuda::RansStatus::kOk);
    REQUIRE_EQ(gpu.stats.failed_frames, std::uint64_t{0});
    REQUIRE(std::equal(gpu.output.begin(), gpu.output.end(), data.begin(), data.end()));
}

}  // namespace

TEST(cuda_rans_decode_lit_matches_cpu) {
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
                            kind, size, static_cast<std::uint32_t>(size * 5 + lanes + ctx_bits));
                        if (table == TableKind::kSingle) {
                            std::fill(data.begin(), data.end(), std::byte{0});
                        }
                        check_decode_matches_cpu(model, data, lanes);
                    }
                }
            }
        }
    }
}

TEST(cuda_rans_decode_lit_roundtrip) {
    if (!require_gpu(__func__)) {
        return;
    }
    // GPU encode -> GPU decode, and CPU decode of the GPU frame.
    for (std::uint8_t ctx_bits = 0; ctx_bits <= 3; ++ctx_bits) {
        const LitModel model =
            make_lit_model(ctx_bits, presence_of(1u << ctx_bits), TableKind::kSkewed);
        const PackedLitModel packed = pack_model(model);
        for (const std::uint32_t lanes : {1u, 3u, 8u, 31u, 32u}) {
            for (const std::size_t size : {std::size_t{1}, std::size_t{1000},
                                          std::size_t{64 * 1024}}) {
                const std::vector<std::byte> data = make_context_data(
                    ctx_bits, 1u << ctx_bits, size, static_cast<std::uint32_t>(size + lanes));
                const std::vector<std::byte> encoded = gpu_encode_lit(packed, data, lanes);
                const std::uint32_t raw_size = static_cast<std::uint32_t>(data.size());

                const GpuLitDecode gpu =
                    gpu_decode_lit(packed, encoded, raw_size, lanes, data.size());
                REQUIRE_EQ(gpu.error, digamma::core::ResourceError::kOk);
                REQUIRE_EQ(gpu.stats.status, digamma::cuda::RansStatus::kOk);
                REQUIRE(std::equal(gpu.output.begin(), gpu.output.end(), data.begin(),
                                   data.end()));

                EncodedFrame frame;
                frame.bytes = encoded;
                frame.lanes = lanes;
                frame.raw_size = raw_size;
                const CpuDecode cpu = cpu_decode_lit(frame, model);
                REQUIRE_EQ(cpu.status, Status::kOk);
                REQUIRE(std::equal(cpu.output.begin(), cpu.output.end(), data.begin(),
                                   data.end()));
            }
        }
    }
}

TEST(cuda_rans_decode_lit_negatives) {
    if (!require_gpu(__func__)) {
        return;
    }
    constexpr std::uint32_t lanes = 8;
    const LitModel model = make_lit_model(3, presence_of(8), TableKind::kSkewed);
    const PackedLitModel packed = pack_model(model);
    const std::vector<std::byte> data = rans_test::make_data(DataKind::kText, 1000, 21);
    const EncodedFrame frame = encode_frame_lit(data, model, lanes);
    const std::uint32_t raw_size = frame.raw_size;

    // Baseline: both decode the pristine frame.
    {
        const CpuDecode cpu = cpu_decode_raw(frame.bytes, raw_size, lanes, model, raw_size);
        REQUIRE_EQ(cpu.status, Status::kOk);
        require_decode_parity(cpu.status,
                              gpu_decode_lit(packed, frame.bytes, raw_size, lanes, raw_size));
    }

    // Corrupt state values: the CPU decoder says kInvalid, the GPU host
    // rejects the frame (kInvalidArgument) or the device reports corrupt.
    for (const std::uint32_t bad_state : {0u, 1u << 31}) {
        std::vector<std::byte> bytes = frame.bytes;
        store_u32_le(bytes.data() + 4, bad_state);
        const CpuDecode cpu = cpu_decode_raw(bytes, raw_size, lanes, model, raw_size);
        REQUIRE_EQ(cpu.status, Status::kInvalid);
        require_decode_parity(cpu.status, gpu_decode_lit(packed, bytes, raw_size, lanes, raw_size));
    }

    // Balanced lane_len changes (the sum stays the payload size): both decoders
    // report the same data status, and whenever either still reports kOk the
    // reconstructed bytes must match. (A header-only rebalance of a valid frame
    // normally fails on the lane that loses a byte, so the kOk branch is a
    // guard rather than an expected outcome.)
    {
        const std::size_t lengths = 4 + 4 * static_cast<std::size_t>(lanes);
        for (std::uint32_t give = 0; give < lanes; ++give) {
            for (std::uint32_t take = 0; take < lanes; ++take) {
                if (give == take) {
                    continue;
                }
                std::vector<std::byte> bytes = frame.bytes;
                const std::uint32_t from = load_u32_le(bytes.data() + lengths + 4 * give);
                if (from == 0) {
                    continue;
                }
                const std::uint32_t to = load_u32_le(bytes.data() + lengths + 4 * take);
                store_u32_le(bytes.data() + lengths + 4 * give, from - 1);
                store_u32_le(bytes.data() + lengths + 4 * take, to + 1);
                const CpuDecode cpu = cpu_decode_raw(bytes, raw_size, lanes, model, raw_size);
                const GpuLitDecode gpu = gpu_decode_lit(packed, bytes, raw_size, lanes, raw_size);
                require_decode_parity(cpu.status, gpu);
                if (gpu.error == digamma::core::ResourceError::kOk &&
                    (cpu.status == Status::kOk ||
                     gpu.stats.status == digamma::cuda::RansStatus::kOk)) {
                    REQUIRE_EQ(cpu.status, Status::kOk);
                    REQUIRE_EQ(gpu.stats.status, digamma::cuda::RansStatus::kOk);
                    REQUIRE(gpu.output == cpu.output);
                }
            }
        }
    }

    // Header raw_size disagrees with the job entry: the CPU decoder reports the
    // frame as corrupt (not invalid), so the GPU path must too.
    {
        std::vector<std::byte> bytes = frame.bytes;
        store_u32_le(bytes.data(), raw_size + 1);
        const GpuLitDecode gpu = gpu_decode_lit(packed, bytes, raw_size, lanes, raw_size);
        REQUIRE_EQ(gpu.error, digamma::core::ResourceError::kOk);
        REQUIRE_EQ(gpu.stats.status, digamma::cuda::RansStatus::kCorrupt);
        REQUIRE_EQ(gpu.stats.first_failed_frame, std::uint32_t{0});
    }

    // Unbalanced lane_len (the sum no longer matches the payload).
    {
        std::vector<std::byte> bytes = frame.bytes;
        const std::size_t lengths = 4 + 4 * static_cast<std::size_t>(lanes);
        store_u32_le(bytes.data() + lengths, load_u32_le(bytes.data() + lengths) + 1);
        const CpuDecode cpu = cpu_decode_raw(bytes, raw_size, lanes, model, raw_size);
        REQUIRE_EQ(cpu.status, Status::kInvalid);
        require_decode_parity(cpu.status, gpu_decode_lit(packed, bytes, raw_size, lanes, raw_size));
    }

    // Corrupt payload byte.
    {
        std::vector<std::byte> bytes = frame.bytes;
        bytes.back() = static_cast<std::byte>(std::to_integer<unsigned>(bytes.back()) ^ 0xFFu);
        const CpuDecode cpu = cpu_decode_raw(bytes, raw_size, lanes, model, raw_size);
        require_decode_parity(cpu.status, gpu_decode_lit(packed, bytes, raw_size, lanes, raw_size));
    }

    // A used context without a table: kCorrupt on both sides.
    {
        const std::uint8_t used =
            static_cast<std::uint8_t>(std::to_integer<std::uint8_t>(data[0]) >> 5);  // ctx_bits = 3
        const LitModel reduced = without_context(model, used);
        const PackedLitModel reduced_packed = pack_model(reduced);
        const CpuDecode cpu = cpu_decode_raw(frame.bytes, raw_size, lanes, reduced, raw_size);
        REQUIRE_EQ(cpu.status, Status::kCorrupt);
        require_decode_parity(
            cpu.status, gpu_decode_lit(reduced_packed, frame.bytes, raw_size, lanes, raw_size));
    }

    // raw_size larger than the output budget.
    {
        const CpuDecode cpu = cpu_decode_raw(frame.bytes, raw_size, lanes, model, raw_size - 1);
        REQUIRE_EQ(cpu.status, Status::kInvalid);
        require_decode_parity(cpu.status,
                              gpu_decode_lit(packed, frame.bytes, raw_size, lanes, raw_size - 1));
    }
}
