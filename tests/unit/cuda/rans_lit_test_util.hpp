#pragma once

// Helpers shared by the CUDA LIT rANS tests: CPU reference frames, packed GPU
// models and the GPU encode/decode wrappers.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <random>
#include <span>
#include <vector>

#include "digamma/codec/dglz2/common.hpp"
#include "digamma/codec/detail/rans/encode_model.hpp"
#include "digamma/codec/detail/rans/model.hpp"
#include "digamma/codec/detail/rans/serialize.hpp"
#include "digamma/codec/rans/common.hpp"
#include "digamma/cuda/rans_lit.hpp"
#include "rans_ctx.hpp"  // private DGLZ2 header: the CPU LIT reference
#include "rans_test_util.hpp"

namespace lit_test {

using digamma::codec::dglz2::LitModel;
using digamma::codec::rans::EncoderOutput;
using digamma::codec::rans::FrequencyTable;
using digamma::codec::rans::Status;
using digamma::codec::rans::kDefaultParams;
using rans_test::CpuDecode;
using rans_test::DataKind;
using rans_test::EncodedFrame;
using rans_test::TableKind;

inline bool require_gpu(const char* name) {
    return digamma::cuda::test::require_device(name);
}

// Presence mask of the first `contexts` contexts.
inline std::uint8_t presence_of(std::uint32_t contexts) {
    return static_cast<std::uint8_t>((1u << contexts) - 1u);
}

// Builds a CPU LIT model: every present context gets the same kind of table.
inline LitModel make_lit_model(std::uint8_t ctx_bits, std::uint8_t presence,
                               TableKind kind) {
    LitModel model;
    model.ctx_bits = ctx_bits;
    model.presence[0] = presence;
    const std::size_t context_count = std::size_t{1} << ctx_bits;
    model.tables.resize(context_count);
    model.luts.resize(context_count);
    for (std::size_t context = 0; context < context_count; ++context) {
        if (((static_cast<unsigned>(presence) >> context) & 1u) == 0u) {
            continue;
        }
        model.tables[context] = rans_test::make_table(kind);
        REQUIRE_EQ(digamma::codec::rans::build_lut(model.tables[context],
                                                   digamma::codec::rans::kScale,
                                                   model.luts[context]),
                   Status::kOk);
    }
    return model;
}

// The model packed for the GPU: tables of the present contexts in increasing
// order. The span inside `model` points at `tables`, which owns the storage.
struct PackedLitModel {
    std::vector<std::uint16_t> tables;
    digamma::cuda::RansLitModel model;
};

inline PackedLitModel pack_model(const LitModel& lit) {
    PackedLitModel packed;
    const std::size_t context_count = std::size_t{1} << lit.ctx_bits;
    for (std::size_t context = 0; context < context_count; ++context) {
        if (digamma::codec::dglz2::detail::lit_present(lit.presence.data(), context) == 0) {
            continue;
        }
        packed.tables.insert(packed.tables.end(), lit.tables[context].freq.begin(),
                             lit.tables[context].freq.end());
    }
    packed.model.ctx_bits = lit.ctx_bits;
    packed.model.presence = lit.presence[0];
    packed.model.tables = packed.tables;
    return packed;
}

// Data that uses exactly `contexts` LIT contexts: the alphabet holds one byte
// per context, with that context in its high ctx_bits bits.
inline std::vector<std::byte> make_context_data(std::uint8_t ctx_bits,
                                               std::uint32_t contexts, std::size_t size,
                                               std::uint32_t seed) {
    std::vector<std::uint8_t> alphabet(contexts);
    for (std::uint32_t context = 0; context < contexts; ++context) {
        alphabet[context] =
            static_cast<std::uint8_t>(context << (8 - ctx_bits));  // ctx_bits 0: all zero
    }
    std::mt19937 rng(seed);
    std::vector<std::byte> data(size);
    for (std::size_t index = 0; index < size; ++index) {
        data[index] = static_cast<std::byte>(alphabet[rng() % alphabet.size()]);
    }
    return data;
}

// Precomputed encoder model per present LIT context: the `encode_models`
// argument of encode_lit. Contexts without a table are left default-built;
// encode_lit never selects them because it checks the presence bitmap first.
inline std::vector<digamma::codec::rans::EncodeModel> encode_models_of(
    const LitModel& model) {
    std::vector<digamma::codec::rans::EncodeModel> encode_models(
        std::size_t{1} << model.ctx_bits);
    for (std::size_t context = 0; context < encode_models.size(); ++context) {
        if (digamma::codec::dglz2::detail::lit_present(model.presence.data(), context) == 0) {
            continue;
        }
        REQUIRE_EQ(digamma::codec::rans::build_encode_model(model.tables[context], kDefaultParams,
                                                           encode_models[context]),
                   Status::kOk);
    }
    return encode_models;
}

// The CPU reference: encode_lit + write_frame.
inline EncodedFrame encode_frame_lit(std::span<const std::byte> data, const LitModel& model,
                                     std::uint32_t lanes) {
    EncoderOutput encoded;
    REQUIRE_EQ(digamma::codec::dglz2::encode_lit(data, model, encode_models_of(model),
                                                 kDefaultParams, lanes, encoded),
               Status::kOk);
    EncodedFrame frame;
    frame.lanes = lanes;
    frame.raw_size = static_cast<std::uint32_t>(data.size());
    REQUIRE_EQ(digamma::codec::rans::write_frame(encoded, frame.raw_size, frame.bytes),
               Status::kOk);
    return frame;
}

// Worst-case slot: header plus two payload bytes per symbol.
inline std::size_t lit_slot_capacity(std::uint32_t lanes, std::size_t symbols) {
    return 4 + 8 * static_cast<std::size_t>(lanes) + 2 * symbols;
}

// Runs the GPU encoder on one segment and returns the serialised frame.
inline std::vector<std::byte> gpu_encode_lit(const PackedLitModel& packed,
                                            std::span<const std::byte> data,
                                            std::uint32_t lanes) {
    digamma::cuda::RansEncodeLitInput input;
    input.symbols = data;
    input.out_offset = 0;
    std::vector<std::byte> payload(lit_slot_capacity(lanes, data.size()));
    auto stream = digamma::cuda::Stream::create();
    REQUIRE(stream.ok());
    auto stats = digamma::cuda::rans_encode_lit_frames(
        packed.model, lanes, std::span<const digamma::cuda::RansEncodeLitInput>(&input, 1),
        payload, stream.value());
    REQUIRE(stats.ok());
    payload.resize(static_cast<std::size_t>(stats.value().bytes_out));
    return payload;
}

// CPU decode of a serialised LIT frame (no structural pre-validation, so the
// decoder's own statuses can be compared with the GPU path).
inline CpuDecode cpu_decode_lit(const EncodedFrame& frame, const LitModel& model) {
    const digamma::codec::rans::FrameView parsed = rans_test::parse_frame(frame);
    CpuDecode result;
    result.status = digamma::codec::dglz2::decode_lit(
        parsed.state, parsed.lane_len, parsed.payload, parsed.raw_size, parsed.raw_size, model,
        kDefaultParams, frame.lanes, result.output);
    return result;
}

// One GPU decode attempt: `error` is kOk when the call ran and the per-frame
// statuses are in `stats`; a structural problem is returned as the call error.
struct GpuLitDecode {
    digamma::core::ResourceError error = digamma::core::ResourceError::kOk;
    digamma::cuda::RansDecodeLitStats stats;
    std::vector<std::byte> output;
};

inline GpuLitDecode gpu_decode_lit(const PackedLitModel& packed,
                                   std::span<const std::byte> frame_bytes,
                                   std::uint32_t raw_size, std::uint32_t lanes,
                                   std::size_t output_size, std::uint32_t out_offset = 0) {
    GpuLitDecode result;
    result.output.assign(output_size, std::byte{0});
    digamma::cuda::RansDecodeLitInput input;
    input.frame = frame_bytes;
    input.raw_size = raw_size;
    input.out_offset = out_offset;
    auto stream = digamma::cuda::Stream::create();
    REQUIRE(stream.ok());
    auto stats = digamma::cuda::rans_decode_lit_frames(
        packed.model, lanes, std::span<const digamma::cuda::RansDecodeLitInput>(&input, 1),
        result.output, stream.value());
    if (!stats) {
        result.error = stats.error();
        return result;
    }
    result.stats = stats.value();
    return result;
}

// Compares a CPU decoder status with the GPU path. Structural problems are
// rejected before the kernel (kInvalidArgument) or reported as a corrupt
// frame, because the device has no separate invalid code.
inline void require_decode_parity(Status cpu_status, const GpuLitDecode& gpu) {
    using digamma::core::ResourceError;
    if (cpu_status == Status::kOk) {
        REQUIRE_EQ(gpu.error, ResourceError::kOk);
        REQUIRE_EQ(gpu.stats.status, digamma::cuda::RansStatus::kOk);
        return;
    }
    if (cpu_status == Status::kInvalid) {
        if (gpu.error != ResourceError::kOk) {
            REQUIRE_EQ(gpu.error, ResourceError::kInvalidArgument);
        } else {
            REQUIRE_EQ(gpu.stats.status, digamma::cuda::RansStatus::kCorrupt);
        }
        return;
    }
    REQUIRE_EQ(gpu.error, ResourceError::kOk);
    REQUIRE_EQ(gpu.stats.status, rans_test::map_status(cpu_status));
}

inline std::uint32_t load_u32_le(const std::byte* data) {
    std::uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
        value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(data[index]))
                 << (8 * index);
    }
    return value;
}

inline void store_u32_le(std::byte* data, std::uint32_t value) {
    for (int index = 0; index < 4; ++index) {
        data[index] = static_cast<std::byte>((value >> (8 * index)) & 0xFFu);
    }
}

// CPU decode straight from the serialised header fields, bypassing the
// structural checks of read_frame so the decoder's own statuses are compared.
inline CpuDecode cpu_decode_raw(std::span<const std::byte> bytes, std::uint32_t raw_size,
                                std::uint32_t lanes, const LitModel& model,
                                std::size_t max_output) {
    std::vector<std::uint32_t> state(lanes);
    std::vector<std::uint32_t> lane_len(lanes);
    for (std::uint32_t lane = 0; lane < lanes; ++lane) {
        state[lane] = load_u32_le(bytes.data() + 4 + 4 * lane);
        lane_len[lane] = load_u32_le(bytes.data() + 4 + 4 * lanes + 4 * lane);
    }
    const std::span<const std::byte> payload = bytes.subspan(4 + 8 * static_cast<std::size_t>(lanes));
    CpuDecode result;
    result.status = digamma::codec::dglz2::decode_lit(state, lane_len, payload, raw_size,
                                                      max_output, model, kDefaultParams, lanes,
                                                      result.output);
    return result;
}

// Rebuilds a model with one context removed: the presence bit cleared and its
// table dropped from the packed tables.
inline LitModel without_context(const LitModel& model, std::size_t context) {
    REQUIRE(((static_cast<unsigned>(model.presence[context / 8]) >> (context % 8)) & 1u) != 0u);
    LitModel reduced = model;
    reduced.presence[context / 8] = static_cast<std::uint8_t>(
        reduced.presence[context / 8] & ~(1u << (context % 8)));
    return reduced;
}

}  // namespace lit_test
