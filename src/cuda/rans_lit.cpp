// Host side of the GPU context-modelled LIT rANS: validation, staging, the
// launch and the frame assembly. The kernels live in
// kernels/rans_encode_lit.cu (and rans_decode_lit.cu for the decoder).

#include "digamma/cuda/rans_lit.hpp"

#if DIGAMMA_HAS_CUDA

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

#include <cuda_runtime.h>

#include "cuda_error.hpp"
#include "rans_internal.hpp"

namespace digamma::cuda {
namespace {

constexpr std::uint32_t kScaleBits = 12;
constexpr std::uint32_t kScale = 1u << kScaleBits;
constexpr std::uint32_t kMaxLanes = 32;
constexpr std::uint32_t kStateLimit = (1u << 23) << 8;  // L << 8
constexpr int kBlockSize = 256;  // threads per CTA of the LIT kernels

void store_u32_le(std::byte* out, std::uint32_t value) noexcept {
    for (int index = 0; index < 4; ++index) {
        out[index] = static_cast<std::byte>((value >> (8 * index)) & 0xFFu);
    }
}

[[nodiscard]] std::uint32_t load_u32_le(const std::byte* data) noexcept {
    std::uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
        value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(data[index]))
                 << (8 * index);
    }
    return value;
}

// Checks the packed model: context count, presence mask, table count and the
// per-table sums. Sets `context_count` on success.
[[nodiscard]] bool valid_model(const RansLitModel& model, std::size_t& context_count) {
    if (model.ctx_bits > 3) {
        return false;
    }
    context_count = std::size_t{1} << model.ctx_bits;
    const unsigned presence_mask = (1u << context_count) - 1u;
    if ((static_cast<unsigned>(model.presence) & ~presence_mask) != 0u) {
        return false;
    }
    const std::size_t present = std::popcount(static_cast<unsigned>(model.presence));
    if (model.tables.size() != present * 256) {
        return false;
    }
    for (std::size_t row = 0; row < present; ++row) {
        std::uint32_t sum = 0;
        for (std::size_t symbol = 0; symbol < 256; ++symbol) {
            sum += model.tables[row * 256 + symbol];
        }
        if (sum != kScale) {
            return false;
        }
    }
    return true;
}

// Drains the stream on an early return so the DeviceBuffers of the caller can
// be destroyed (freed) only after the queued copies/kernels stopped using
// them. The successful path dismisses it after its own synchronize.
class StreamDrain {
public:
    explicit StreamDrain(cudaStream_t stream) : stream_(stream) {}
    ~StreamDrain() {
        if (!dismissed_) {
            cudaStreamSynchronize(stream_);  // best effort: the error is returned by the caller
        }
    }
    StreamDrain(const StreamDrain&) = delete;
    StreamDrain& operator=(const StreamDrain&) = delete;
    void dismiss() noexcept { dismissed_ = true; }

private:
    cudaStream_t stream_ = nullptr;
    bool dismissed_ = false;
};

// One device scratch buffer carved into aligned regions.
class Scratch {
public:
    [[nodiscard]] static core::Result<Scratch, core::ResourceError> create(
        std::size_t table_bytes, std::size_t symbol_bytes, std::size_t descriptor_bytes,
        std::size_t block_bytes, std::size_t state_bytes, std::size_t length_bytes) {
        Scratch scratch;
        const auto take = [&scratch](std::size_t bytes) {
            scratch.offset_ = (scratch.offset_ + 255u) & ~std::size_t{255};
            const std::size_t at = scratch.offset_;
            scratch.offset_ += bytes;
            return at;
        };
        scratch.tables_offset_ = take(table_bytes);
        scratch.symbols_offset_ = take(symbol_bytes);
        scratch.descriptors_offset_ = take(descriptor_bytes);
        scratch.blocks_offset_ = take(block_bytes);
        scratch.states_offset_ = take(state_bytes);
        scratch.lengths_offset_ = take(length_bytes);
        scratch.error_offset_ = take(sizeof(std::uint32_t));
        core::Result<DeviceBuffer, core::ResourceError> buffer =
            DeviceBuffer::allocate(scratch.offset_);
        if (!buffer) {
            return buffer.error();
        }
        scratch.buffer_ = std::move(buffer).value();
        return scratch;
    }

    [[nodiscard]] std::uint8_t* base() const noexcept {
        return static_cast<std::uint8_t*>(buffer_.data());
    }
    [[nodiscard]] std::uint16_t* tables() const noexcept {
        return reinterpret_cast<std::uint16_t*>(base() + tables_offset_);
    }
    [[nodiscard]] std::uint8_t* symbols() const noexcept { return base() + symbols_offset_; }
    [[nodiscard]] detail::RansEncodeDesc* descriptors() const noexcept {
        return reinterpret_cast<detail::RansEncodeDesc*>(base() + descriptors_offset_);
    }
    [[nodiscard]] detail::RansBlockDesc* blocks() const noexcept {
        return reinterpret_cast<detail::RansBlockDesc*>(base() + blocks_offset_);
    }
    [[nodiscard]] std::uint32_t* states() const noexcept {
        return reinterpret_cast<std::uint32_t*>(base() + states_offset_);
    }
    [[nodiscard]] std::uint32_t* lengths() const noexcept {
        return reinterpret_cast<std::uint32_t*>(base() + lengths_offset_);
    }
    [[nodiscard]] std::uint32_t* error() const noexcept {
        return reinterpret_cast<std::uint32_t*>(base() + error_offset_);
    }

private:
    Scratch() = default;

    DeviceBuffer buffer_;
    std::size_t offset_ = 0;
    std::size_t tables_offset_ = 0;
    std::size_t symbols_offset_ = 0;
    std::size_t descriptors_offset_ = 0;
    std::size_t blocks_offset_ = 0;
    std::size_t states_offset_ = 0;
    std::size_t lengths_offset_ = 0;
    std::size_t error_offset_ = 0;
};

}  // namespace

core::Result<RansEncodeLitStats, core::ResourceError> rans_encode_lit_frames(
    const RansLitModel& model, std::uint32_t lanes, std::span<const RansEncodeLitInput> frames,
    std::span<std::byte> payload_out, Stream& stream) {
    std::size_t context_count = 0;
    if (!valid_model(model, context_count)) {
        return core::ResourceError::kInvalidArgument;
    }
    if (lanes == 0 || lanes > kMaxLanes) {
        return core::ResourceError::kInvalidArgument;
    }
    if (frames.size() > std::numeric_limits<std::uint32_t>::max() / lanes) {
        // The kernel indexes states/lengths with frame_index * lanes + lane.
        return core::ResourceError::kInvalidArgument;
    }

    const std::uint32_t header_stride = 4u + 8u * lanes;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> slots;
    slots.reserve(frames.size());
    std::uint64_t total_symbols = 0;
    for (const RansEncodeLitInput& frame : frames) {
        if (frame.symbols.empty() ||
            frame.symbols.size() > std::numeric_limits<std::uint32_t>::max()) {
            return core::ResourceError::kInvalidArgument;
        }
        const std::uint64_t start = frame.out_offset;
        const std::uint64_t end = start + header_stride + 2ull * frame.symbols.size();
        if (end > payload_out.size()) {
            return core::ResourceError::kInvalidArgument;
        }
        slots.emplace_back(start, end);
        total_symbols += frame.symbols.size();
        if (total_symbols > std::numeric_limits<std::uint32_t>::max()) {
            return core::ResourceError::kInvalidArgument;  // u32 symbol offsets in staging
        }
    }
    std::sort(slots.begin(), slots.end());
    for (std::size_t index = 1; index < slots.size(); ++index) {
        if (slots[index].first < slots[index - 1].second) {
            return core::ResourceError::kInvalidArgument;
        }
    }
    RansEncodeLitStats stats;
    stats.frames = frames.size();
    stats.symbols = total_symbols;
    if (frames.empty()) {
        return stats;
    }

    // --- Host staging ------------------------------------------------------
    std::vector<std::uint8_t> symbol_arena(total_symbols);
    std::vector<detail::RansEncodeDesc> descriptors(frames.size());
    std::uint32_t symbol_offset = 0;
    for (std::size_t index = 0; index < frames.size(); ++index) {
        const RansEncodeLitInput& frame = frames[index];
        std::copy(frame.symbols.begin(), frame.symbols.end(),
                  reinterpret_cast<std::byte*>(symbol_arena.data()) + symbol_offset);
        descriptors[index] = detail::RansEncodeDesc{
            symbol_offset, frame.out_offset, static_cast<std::uint32_t>(frame.symbols.size()),
            static_cast<std::uint32_t>(index)};
        symbol_offset += static_cast<std::uint32_t>(frame.symbols.size());
    }

    // One CTA covers (Threads/32) warps of 32/lanes frames each.
    const std::uint32_t frames_per_cta = (kBlockSize / 32) * (32u / lanes);
    const std::size_t block_count = (frames.size() + frames_per_cta - 1) / frames_per_cta;
    std::vector<detail::RansBlockDesc> blocks(block_count);
    for (std::size_t index = 0; index < block_count; ++index) {
        const std::uint32_t base = static_cast<std::uint32_t>(index * frames_per_cta);
        const std::uint32_t count = static_cast<std::uint32_t>(
            std::min<std::size_t>(frames_per_cta, frames.size() - base));
        blocks[index] = detail::RansBlockDesc{base, count, 0, 0};
    }

    // --- Device buffers ----------------------------------------------------
    const std::size_t table_bytes =
        std::popcount(static_cast<unsigned>(model.presence)) * 256 * sizeof(std::uint16_t);
    core::Result<Scratch, core::ResourceError> scratch = Scratch::create(
        table_bytes, symbol_arena.size(), descriptors.size() * sizeof(detail::RansEncodeDesc),
        blocks.size() * sizeof(detail::RansBlockDesc),
        frames.size() * lanes * sizeof(std::uint32_t),
        frames.size() * lanes * sizeof(std::uint32_t));
    if (!scratch) {
        return scratch.error();
    }
    Scratch staging = std::move(scratch).value();
    core::Result<DeviceBuffer, core::ResourceError> payload_buffer =
        DeviceBuffer::allocate(payload_out.size());
    if (!payload_buffer) {
        return payload_buffer.error();
    }
    DeviceBuffer payload = std::move(payload_buffer).value();

    // --- Upload ------------------------------------------------------------
    StreamDrain drain(stream.handle());
    const auto upload = [&stream](void* destination, const void* source,
                                  std::size_t bytes) -> core::ResourceError {
        if (bytes == 0) {
            return core::ResourceError::kOk;
        }
        const core::Result<void, core::ResourceError> copied =
            copy_h2d_async(destination, source, bytes, stream.handle());
        return copied ? core::ResourceError::kOk : copied.error();
    };
    if (const core::ResourceError error =
            upload(staging.tables(), model.tables.data(), table_bytes);
        error != core::ResourceError::kOk) {
        return error;
    }
    if (const core::ResourceError error =
            upload(staging.symbols(), symbol_arena.data(), symbol_arena.size());
        error != core::ResourceError::kOk) {
        return error;
    }
    if (const core::ResourceError error =
            upload(staging.descriptors(), descriptors.data(),
                   descriptors.size() * sizeof(detail::RansEncodeDesc));
        error != core::ResourceError::kOk) {
        return error;
    }
    if (const core::ResourceError error =
            upload(staging.blocks(), blocks.data(),
                   blocks.size() * sizeof(detail::RansBlockDesc));
        error != core::ResourceError::kOk) {
        return error;
    }
    const std::uint32_t zero = 0;
    if (const core::ResourceError error =
            upload(staging.error(), &zero, sizeof(zero));
        error != core::ResourceError::kOk) {
        return error;
    }

    // --- Launch ------------------------------------------------------------
    detail::RansEncodeLitLaunchArgs args;
    args.freq = staging.tables();
    args.ctx_bits = model.ctx_bits;
    args.presence = model.presence;
    args.lanes = lanes;
    args.blocks = staging.blocks();
    args.block_count = static_cast<std::uint32_t>(block_count);
    args.frames = staging.descriptors();
    args.symbols = staging.symbols();
    args.payload = static_cast<std::uint8_t*>(payload.data());
    args.states = staging.states();
    args.lengths = staging.lengths();
    args.error = staging.error();
    args.stream = stream.handle();
    args.block_size = kBlockSize;
    if (const cudaError_t status = detail::rans_encode_lit_launch(args); status != cudaSuccess) {
        return detail::to_resource_error(status);
    }
    if (const core::Result<void, core::ResourceError> synchronized = stream.synchronize();
        !synchronized) {
        return synchronized.error();
    }
    drain.dismiss();

    // --- Read back and assemble the frames ---------------------------------
    std::vector<std::uint32_t> states(frames.size() * lanes);
    std::vector<std::uint32_t> lengths(frames.size() * lanes);
    std::uint32_t error = 0;
    if (const core::Result<void, core::ResourceError> copied = copy_d2h(
            staging.states(), states.data(), states.size() * sizeof(std::uint32_t));
        !copied) {
        return copied.error();
    }
    if (const core::Result<void, core::ResourceError> copied = copy_d2h(
            staging.lengths(), lengths.data(), lengths.size() * sizeof(std::uint32_t));
        !copied) {
        return copied.error();
    }
    if (const core::Result<void, core::ResourceError> copied =
            copy_d2h(staging.error(), &error, sizeof(error));
        !copied) {
        return copied.error();
    }
    if (error != 0) {
        // Bit 1: a context without a table or a zero frequency (the CPU
        // encoder rejects those as invalid); the other bits are kernel bugs.
        return (error & 1u) != 0 ? core::ResourceError::kInvalidArgument
                                : core::ResourceError::kDeviceError;
    }

    for (std::size_t frame = 0; frame < frames.size(); ++frame) {
        const RansEncodeLitInput& input = frames[frame];
        std::uint64_t region_total = 0;
        for (std::uint32_t lane = 0; lane < lanes; ++lane) {
            region_total += lengths[frame * lanes + lane];
        }
        // The lane regions are contiguous in lane order, right after the header.
        if (region_total > 0) {
            if (const core::Result<void, core::ResourceError> copied = copy_d2h(
                    static_cast<const std::uint8_t*>(payload.data()) + input.out_offset +
                        header_stride,
                    payload_out.data() + input.out_offset + header_stride, region_total);
                !copied) {
                return copied.error();
            }
        }
        std::byte* header = payload_out.data() + input.out_offset;
        store_u32_le(header, static_cast<std::uint32_t>(input.symbols.size()));
        for (std::uint32_t lane = 0; lane < lanes; ++lane) {
            store_u32_le(header + 4 + 4 * lane, states[frame * lanes + lane]);
            store_u32_le(header + 4 + 4 * lanes + 4 * lane, lengths[frame * lanes + lane]);
        }
        stats.bytes_out += header_stride + region_total;
    }
    return stats;
}

core::Result<RansDecodeLitStats, core::ResourceError> rans_decode_lit_frames(
    const RansLitModel& model, std::uint32_t lanes, std::span<const RansDecodeLitInput> frames,
    std::span<std::byte> output, Stream& stream) {
    std::size_t context_count = 0;
    if (!valid_model(model, context_count)) {
        return core::ResourceError::kInvalidArgument;
    }
    if (lanes == 0 || lanes > kMaxLanes) {
        return core::ResourceError::kInvalidArgument;
    }
    if (output.size() > std::numeric_limits<std::uint32_t>::max()) {
        // The kernel addresses the output with desc.out_offset + index in u32.
        return core::ResourceError::kInvalidArgument;
    }

    const std::uint32_t header_stride = 4u + 8u * lanes;
    std::uint64_t header_bytes = 0;
    std::uint64_t payload_bytes = 0;
    std::uint64_t total_raw = 0;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> slots;
    slots.reserve(frames.size());
    // Frames whose header raw_size disagrees with the job entry: the CPU
    // decoder rejects those as corrupt, so they are reported through the frame
    // statuses instead of failing the whole call.
    std::vector<std::uint8_t> header_mismatch(frames.size(), 0);
    for (std::size_t index = 0; index < frames.size(); ++index) {
        const RansDecodeLitInput& frame = frames[index];
        if (frame.raw_size == 0 || frame.frame.size() < header_stride) {
            return core::ResourceError::kInvalidArgument;
        }
        if (load_u32_le(frame.frame.data()) != frame.raw_size) {
            header_mismatch[index] = 1;
        }
        const std::size_t payload_size = frame.frame.size() - header_stride;
        if (payload_size > std::numeric_limits<std::uint32_t>::max()) {
            return core::ResourceError::kInvalidArgument;  // u32 staging offsets below
        }
        std::uint64_t lane_total = 0;
        for (std::uint32_t lane = 0; lane < lanes; ++lane) {
            lane_total += load_u32_le(frame.frame.data() + 4 + 4 * lanes + 4 * lane);
            const std::uint32_t state = load_u32_le(frame.frame.data() + 4 + 4 * lane);
            if (state == 0 || state >= kStateLimit) {
                return core::ResourceError::kInvalidArgument;
            }
        }
        if (lane_total != payload_size) {
            return core::ResourceError::kInvalidArgument;
        }
        if (static_cast<std::uint64_t>(frame.out_offset) + frame.raw_size > output.size()) {
            return core::ResourceError::kInvalidArgument;
        }
        slots.emplace_back(frame.out_offset,
                           static_cast<std::uint64_t>(frame.out_offset) + frame.raw_size);
        header_bytes += header_stride;
        payload_bytes += lane_total;
        total_raw += frame.raw_size;
    }
    // Same contract as the generic decode: the frames cover the output
    // exactly and do not overlap.
    if (total_raw != output.size()) {
        return core::ResourceError::kInvalidArgument;
    }
    std::sort(slots.begin(), slots.end());
    for (std::size_t index = 1; index < slots.size(); ++index) {
        if (slots[index].first < slots[index - 1].second) {
            return core::ResourceError::kInvalidArgument;
        }
    }
    RansDecodeLitStats stats;
    stats.frames = frames.size();
    if (frames.empty()) {
        return stats;
    }

    // --- Host staging ------------------------------------------------------
    std::vector<std::uint32_t> header_arena(header_bytes / 4);
    std::vector<std::uint8_t> payload_arena(payload_bytes);
    std::vector<detail::RansFrameDesc> descriptors(frames.size());
    std::uint32_t header_offset = 0;
    std::uint32_t payload_offset = 0;
    for (std::size_t index = 0; index < frames.size(); ++index) {
        const RansDecodeLitInput& frame = frames[index];
        const std::size_t payload_size = frame.frame.size() - header_stride;
        // The frame descriptors address the arenas with u32 offsets.
        if (header_offset > std::numeric_limits<std::uint32_t>::max() - header_stride ||
            payload_offset > std::numeric_limits<std::uint32_t>::max() - payload_size) {
            return core::ResourceError::kInvalidArgument;
        }
        std::memcpy(reinterpret_cast<std::byte*>(header_arena.data()) + header_offset,
                    frame.frame.data(), header_stride);
        if (payload_size > 0) {
            std::memcpy(payload_arena.data() + payload_offset, frame.frame.data() + header_stride,
                        payload_size);
        }
        // A mismatched frame is not decoded (the CPU rejects it before its
        // decoder runs) and gets its corrupt status on the host below.
        descriptors[index] = detail::RansFrameDesc{
            header_offset, payload_offset, frame.out_offset,
            header_mismatch[index] != 0 ? 0u : frame.raw_size,
            static_cast<std::uint32_t>(index)};
        header_offset += header_stride;
        payload_offset += static_cast<std::uint32_t>(payload_size);
        stats.symbols += frame.raw_size;
    }

    const std::uint32_t frames_per_cta = (kBlockSize / 32) * (32u / lanes);
    const std::size_t block_count = (frames.size() + frames_per_cta - 1) / frames_per_cta;
    std::vector<detail::RansBlockDesc> blocks(block_count);
    for (std::size_t index = 0; index < block_count; ++index) {
        const std::uint32_t base = static_cast<std::uint32_t>(index * frames_per_cta);
        const std::uint32_t count = static_cast<std::uint32_t>(
            std::min<std::size_t>(frames_per_cta, frames.size() - base));
        blocks[index] = detail::RansBlockDesc{base, count, 0, 0};
    }

    // --- Device buffers ----------------------------------------------------
    const std::size_t table_bytes =
        std::popcount(static_cast<unsigned>(model.presence)) * 256 * sizeof(std::uint16_t);
    core::Result<DeviceBuffer, core::ResourceError> table_buffer =
        DeviceBuffer::allocate(table_bytes);
    if (!table_buffer) {
        return table_buffer.error();
    }
    core::Result<DeviceBuffer, core::ResourceError> header_buffer =
        DeviceBuffer::allocate(header_arena.size() * sizeof(std::uint32_t));
    if (!header_buffer) {
        return header_buffer.error();
    }
    // At least one byte: an all-zero-length payload would hand a null pointer
    // to the kernel (the same convention as the generic decode path).
    core::Result<DeviceBuffer, core::ResourceError> payload_buffer =
        DeviceBuffer::allocate(std::max<std::size_t>(payload_arena.size(), 1));
    if (!payload_buffer) {
        return payload_buffer.error();
    }
    core::Result<DeviceBuffer, core::ResourceError> descriptor_buffer =
        DeviceBuffer::allocate(descriptors.size() * sizeof(detail::RansFrameDesc));
    if (!descriptor_buffer) {
        return descriptor_buffer.error();
    }
    core::Result<DeviceBuffer, core::ResourceError> block_buffer =
        DeviceBuffer::allocate(blocks.size() * sizeof(detail::RansBlockDesc));
    if (!block_buffer) {
        return block_buffer.error();
    }
    core::Result<DeviceBuffer, core::ResourceError> status_buffer =
        DeviceBuffer::allocate(frames.size());
    if (!status_buffer) {
        return status_buffer.error();
    }
    core::Result<DeviceBuffer, core::ResourceError> output_buffer =
        DeviceBuffer::allocate(output.size());
    if (!output_buffer) {
        return output_buffer.error();
    }

    // --- Upload ------------------------------------------------------------
    StreamDrain drain(stream.handle());
    const auto upload = [&stream](void* destination, const void* source,
                                  std::size_t bytes) -> core::ResourceError {
        if (bytes == 0) {
            return core::ResourceError::kOk;
        }
        const core::Result<void, core::ResourceError> copied =
            copy_h2d_async(destination, source, bytes, stream.handle());
        return copied ? core::ResourceError::kOk : copied.error();
    };
    const auto upload_table = upload(table_buffer.value().data(), model.tables.data(),
                                     table_bytes);
    if (upload_table != core::ResourceError::kOk) {
        return upload_table;
    }
    const auto upload_header = upload(header_buffer.value().data(), header_arena.data(),
                                     header_arena.size() * sizeof(std::uint32_t));
    if (upload_header != core::ResourceError::kOk) {
        return upload_header;
    }
    const auto upload_payload = upload(payload_buffer.value().data(), payload_arena.data(),
                                      payload_arena.size());
    if (upload_payload != core::ResourceError::kOk) {
        return upload_payload;
    }
    const auto upload_descriptors =
        upload(descriptor_buffer.value().data(), descriptors.data(),
               descriptors.size() * sizeof(detail::RansFrameDesc));
    if (upload_descriptors != core::ResourceError::kOk) {
        return upload_descriptors;
    }
    const auto upload_blocks = upload(block_buffer.value().data(), blocks.data(),
                                      blocks.size() * sizeof(detail::RansBlockDesc));
    if (upload_blocks != core::ResourceError::kOk) {
        return upload_blocks;
    }

    // --- Launch ------------------------------------------------------------
    detail::RansDecodeLitLaunchArgs args;
    args.freq = static_cast<const std::uint16_t*>(table_buffer.value().data());
    args.ctx_bits = model.ctx_bits;
    args.presence = model.presence;
    args.lanes = lanes;
    args.blocks = static_cast<const detail::RansBlockDesc*>(block_buffer.value().data());
    args.block_count = static_cast<std::uint32_t>(block_count);
    args.frames = static_cast<const detail::RansFrameDesc*>(descriptor_buffer.value().data());
    args.header_arena = static_cast<const std::uint32_t*>(header_buffer.value().data());
    args.payload_arena = static_cast<const std::uint8_t*>(payload_buffer.value().data());
    args.output = static_cast<std::uint8_t*>(output_buffer.value().data());
    args.statuses = static_cast<std::uint8_t*>(status_buffer.value().data());
    args.stream = stream.handle();
    args.block_size = kBlockSize;
    if (const cudaError_t status = detail::rans_decode_lit_launch(args); status != cudaSuccess) {
        return detail::to_resource_error(status);
    }
    if (const core::Result<void, core::ResourceError> synchronized = stream.synchronize();
        !synchronized) {
        return synchronized.error();
    }
    drain.dismiss();

    // --- Read back ---------------------------------------------------------
    std::vector<std::uint8_t> statuses(frames.size());
    if (const core::Result<void, core::ResourceError> copied =
            copy_d2h(status_buffer.value().data(), statuses.data(), statuses.size());
        !copied) {
        return copied.error();
    }
    for (std::size_t index = 0; index < frames.size(); ++index) {
        if (header_mismatch[index] != 0) {
            statuses[index] = 2;  // corrupt, as the CPU decoder reports it
        }
    }
    const bool all_decoded = std::all_of(statuses.begin(), statuses.end(),
                                        [](std::uint8_t code) { return code == 0; });
    if (all_decoded) {
        if (const core::Result<void, core::ResourceError> copied =
                copy_d2h(output_buffer.value().data(), output.data(), output.size());
            !copied) {
            return copied.error();
        }
    } else {
        // Copy only the frames that decoded: the bytes of a failed frame are
        // unspecified on the device and must not overwrite `output`.
        for (std::size_t index = 0; index < frames.size(); ++index) {
            const RansDecodeLitInput& frame = frames[index];
            if (statuses[index] != 0 || frame.raw_size == 0) {
                continue;
            }
            if (const core::Result<void, core::ResourceError> copied = copy_d2h(
                    static_cast<const std::uint8_t*>(output_buffer.value().data()) +
                        frame.out_offset,
                    output.data() + frame.out_offset, frame.raw_size);
                !copied) {
                return copied.error();
            }
        }
    }

    for (std::size_t index = 0; index < frames.size(); ++index) {
        const std::uint8_t code = statuses[index];
        if (code == 0) {
            stats.bytes_out += frames[index].raw_size;
            continue;
        }
        ++stats.failed_frames;
        if (stats.first_failed_frame == kNoFailedFrame) {
            stats.first_failed_frame = static_cast<std::uint32_t>(index);
            stats.first_failed_status =
                code == 1 ? RansStatus::kTruncated : RansStatus::kCorrupt;
        }
    }
    stats.status = stats.first_failed_status;
    return stats;
}

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
