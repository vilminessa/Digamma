// CUDA adapter for the DGLZ2 entropy backend seam. Plain frames go through
// the multi-table rANS path, context-modelled LIT frames through the LIT path;
// both write into the block's output arena, so the codec still does one D2H of
// the block instead of one per frame.

#include "digamma/cuda/dglz2_backend.hpp"

#if DIGAMMA_HAS_CUDA

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

#include <cuda_runtime.h>

#include "cuda_util.hpp"
#include "digamma/codec/detail/dglz2/lit_tables.hpp"
#include "digamma/codec/detail/rans/model.hpp"
#include "digamma/cuda/rans.hpp"
#include "digamma/cuda/rans_lit.hpp"
#include "rans_internal.hpp"

namespace digamma::cuda {
namespace {

using codec::dglz2::BackendError;
using codec::dglz2::ContextModel;
using codec::dglz2::DecodeJob;
using codec::dglz2::DecodeOutcome;
using codec::dglz2::EncodeJob;
using codec::dglz2::EncodeOutcome;
using codec::dglz2::Metrics;

constexpr std::uint32_t kMaxLanes = 32;
constexpr std::uint32_t kScale = 1u << 12;
constexpr std::size_t kStreamCount = 8;
constexpr std::size_t kAlign = 256;
// The LIT kernels keep one row per context in shared memory, which caps them at
// 2^3 contexts (24 KiB per CTA, two CTAs per SM). 2^4 contexts would need
// 48 KiB per CTA, and with a single static allocation every launch - including
// the common k <= 3 ones - would pay that size, so higher context counts are
// declined and the CPU finishes the block.
constexpr std::uint8_t kMaxLitCtxBits = 3;

[[nodiscard]] std::size_t align_up(std::size_t value) noexcept {
    return (value + kAlign - 1) & ~(kAlign - 1);
}

// Drains the stream on early returns so the DeviceBuffer of the caller is
// freed only after the queued copies/kernels stopped using it (the same guard
// as rans_lit.cpp). The successful path dismisses it after its synchronize.
class StreamDrain {
public:
    explicit StreamDrain(cudaStream_t stream) : stream_(stream) {}
    ~StreamDrain() {
        if (!dismissed_) {
            cudaStreamSynchronize(stream_);  // best effort: the caller reports the error
        }
    }
    StreamDrain(const StreamDrain&) = delete;
    StreamDrain& operator=(const StreamDrain&) = delete;
    void dismiss() noexcept { dismissed_ = true; }

private:
    cudaStream_t stream_ = nullptr;
    bool dismissed_ = false;
};

// What the LIT kernels can take: at most 2^3 context rows and a presence
// bitmap that covers them. Anything else goes back to the CPU.
[[nodiscard]] bool lit_supported(const codec::dglz2::ContextModel& model) noexcept {
    return model.ctx_bits <= kMaxLitCtxBits && !model.presence.empty();
}

using detail::DeviceGuard;

[[nodiscard]] codec::dglz2::Status to_codec_status(RansStatus status) noexcept {
    switch (status) {
        case RansStatus::kOk:
            return codec::dglz2::Status::kOk;
        case RansStatus::kTruncated:
            return codec::dglz2::Status::kTruncated;
        case RansStatus::kCorrupt:
            return codec::dglz2::Status::kCorrupt;
    }
    return codec::dglz2::Status::kCorrupt;
}

// kInvalidArgument is a data error: the CPU path reports kInvalid, so it must
// not look like a device failure (that would trigger a pointless CPU retry).
[[nodiscard]] codec::dglz2::DecodeOutcome to_decode_failure(
    core::ResourceError error) noexcept {
    if (error == core::ResourceError::kOutOfMemory) {
        return {BackendError::kOutOfMemory, codec::dglz2::Status::kOk};
    }
    if (error == core::ResourceError::kInvalidArgument) {
        return {BackendError::kOk, codec::dglz2::Status::kInvalid};
    }
    return {BackendError::kDeviceError, codec::dglz2::Status::kOk};
}

[[nodiscard]] codec::dglz2::EncodeOutcome to_encode_failure(
    core::ResourceError error) noexcept {
    const codec::dglz2::DecodeOutcome mapped = to_decode_failure(error);
    return {mapped.error, mapped.status};
}

class CudaEntropyBackend final : public codec::dglz2::Backend {
public:
    CudaEntropyBackend(std::uint64_t vram_budget, int device)
        : vram_budget_(vram_budget), device_(device) {}

    [[nodiscard]] const char* name() const noexcept override { return "cuda"; }

    [[nodiscard]] DecodeOutcome decode(const DecodeJob& job,
                                       std::span<std::byte> out) override {
        // Parallel extraction workers share this backend instance and its
        // stream/workspace; serialize every public entry point.
        const std::lock_guard<std::mutex> lock(mutex_);
        ++metrics_.calls;
        if (job.lanes == 0 || job.lanes > kMaxLanes || out.size() != job.total_raw) {
            return {BackendError::kOk, codec::dglz2::Status::kInvalid};
        }
        std::uint64_t estimate = job.tables.size() * 256 * sizeof(std::uint16_t);
        for (const codec::dglz2::DecodeFrameJob& item : job.frames) {
            estimate += item.frame.size() + item.raw_size + 8;
        }
        if (!budget_allows(estimate)) {
            return {BackendError::kDeclined, codec::dglz2::Status::kOk};
        }

        const DeviceGuard guard(device_);
        const std::uint32_t header_stride = 4 + 8 * job.lanes;

        // Split the job: plain frames go to rans_decode_frames (one table per
        // stream), LIT frames to rans_decode_lit_frames (one context model).
        std::vector<RansFrameView> plain_views;
        std::vector<std::uint32_t> plain_targets;  // absolute out offsets
        std::vector<std::size_t> plain_positions;  // index of the frame in job.frames
        std::vector<RansDecodeLitInput> lit_inputs;
        std::vector<std::uint32_t> lit_targets;
        std::vector<std::size_t> lit_positions;
        const ContextModel* lit_model = nullptr;
        for (std::size_t index = 0; index < job.frames.size(); ++index) {
            const codec::dglz2::DecodeFrameJob& item = job.frames[index];
            if (item.out_offset > out.size() || item.raw_size > out.size() - item.out_offset) {
                return {BackendError::kOk, codec::dglz2::Status::kInvalid};
            }
            if (item.frame.size() < header_stride) {
                return {BackendError::kOk, codec::dglz2::Status::kTruncated};
            }
            if (item.context != nullptr) {
                if (lit_model != nullptr && lit_model != item.context) {
                    return {BackendError::kDeclined, codec::dglz2::Status::kOk};
                }
                if (!lit_supported(*item.context)) {
                    // Order-1 contexts beyond the shared-memory budget: the CPU
                    // finishes this block.
                    return {BackendError::kDeclined, codec::dglz2::Status::kOk};
                }
                lit_model = item.context;
                RansDecodeLitInput input;
                input.frame = item.frame;
                input.raw_size = item.raw_size;
                input.out_offset = item.out_offset;
                lit_inputs.push_back(input);
                lit_targets.push_back(item.out_offset);
                lit_positions.push_back(index);
            } else {
                if (item.table_index >= job.tables.size()) {
                    return {BackendError::kOk, codec::dglz2::Status::kInvalid};
                }
                RansFrameView view;
                view.header = item.frame.subspan(0, header_stride);
                view.payload = item.frame.subspan(header_stride);
                view.raw_size = item.raw_size;
                view.out_offset = item.out_offset;
                view.table_index = item.table_index;
                plain_views.push_back(view);
                plain_targets.push_back(item.out_offset);
                plain_positions.push_back(index);
            }
        }

        // Both groups run even if one fails: the codec walks job.frames in
        // order, so the reported error must be the one of the frame with the
        // lowest original index, whichever group it belongs to.
        std::uint32_t first_failed = kNoFailedFrame;
        RansStatus first_failed_status = RansStatus::kOk;
        // A host-level failure concerns a whole group, not one frame: it is
        // pinned to the group's first frame so it competes with the data
        // errors of the other group by original index, like the CPU walk.
        DecodeOutcome host_failure{BackendError::kOk, codec::dglz2::Status::kOk};
        std::uint32_t host_failure_index = kNoFailedFrame;
        const auto record_host_failure = [&](DecodeOutcome failure, std::uint32_t index) {
            if (host_failure_index == kNoFailedFrame || index < host_failure_index) {
                host_failure = failure;
                host_failure_index = index;
            }
        };

        if (!plain_views.empty()) {
            // rans_decode_frames wants output.size() == raw total of its
            // frames, so the group decodes into its own arena and is scattered
            // into `out` afterwards.
            const std::vector<std::uint16_t> frequency = gather_tables(job.tables);
            std::vector<std::byte> group = arena_of(plain_views);
            std::uint32_t running = 0;
            for (RansFrameView& view : plain_views) {
                view.out_offset = running;
                running += view.raw_size;
            }
            auto stats = rans_decode_frames(frequency.data(),
                                            static_cast<std::uint32_t>(job.tables.size()),
                                            job.lanes, plain_views, group, stream_, workspace_);
            if (!stats) {
                record_host_failure(to_decode_failure(stats.error()),
                                    static_cast<std::uint32_t>(plain_positions.front()));
            } else if (stats.value().status != RansStatus::kOk) {
                first_failed = static_cast<std::uint32_t>(
                    plain_positions[stats.value().first_failed_frame]);
                first_failed_status = stats.value().first_failed_status;
            } else {
                scatter(group, plain_views, plain_targets, out);
            }
        }

        if (!lit_inputs.empty()) {
            const PackedLit packed = pack_model(*lit_model);
            if (!packed.valid) {
                // The CPU path rejects the same model as invalid when it
                // expands it for the first LIT frame.
                record_host_failure({BackendError::kOk, codec::dglz2::Status::kInvalid},
                                    static_cast<std::uint32_t>(lit_positions.front()));
            } else {
                std::vector<std::byte> group = arena_of(lit_inputs);
                std::uint32_t running = 0;
                for (RansDecodeLitInput& input : lit_inputs) {
                    input.out_offset = running;
                    running += input.raw_size;
                }
                auto stats =
                    rans_decode_lit_frames(packed.model, job.lanes, lit_inputs, group, stream_);
                if (!stats) {
                    record_host_failure(to_decode_failure(stats.error()),
                                        static_cast<std::uint32_t>(lit_positions.front()));
                } else if (stats.value().status != RansStatus::kOk) {
                    const std::uint32_t lit_index = static_cast<std::uint32_t>(
                        lit_positions[stats.value().first_failed_frame]);
                    if (first_failed == kNoFailedFrame || lit_index < first_failed) {
                        first_failed = lit_index;
                        first_failed_status = stats.value().first_failed_status;
                    }
                } else {
                    std::uint32_t offset = 0;
                    for (std::size_t index = 0; index < lit_inputs.size(); ++index) {
                        std::copy(group.begin() + offset,
                                  group.begin() + offset + lit_inputs[index].raw_size,
                                  out.begin() + lit_targets[index]);
                        offset += lit_inputs[index].raw_size;
                    }
                }
            }
        }

        if (first_failed != kNoFailedFrame &&
            (host_failure_index == kNoFailedFrame || first_failed < host_failure_index)) {
            return {BackendError::kOk, to_codec_status(first_failed_status)};
        }
        if (host_failure_index != kNoFailedFrame) {
            return host_failure;
        }

        metrics_.frames += job.frames.size();
        metrics_.raw_bytes += job.total_raw;
        ++metrics_.accelerated_calls;
        return {BackendError::kOk, codec::dglz2::Status::kOk};
    }

    [[nodiscard]] EncodeOutcome encode(const EncodeJob& job,
                                       std::span<std::byte> payload_out) override {
        const std::lock_guard<std::mutex> lock(mutex_);
        ++metrics_.calls;
        if (job.lanes == 0 || job.lanes > kMaxLanes ||
            job.written.size() != job.frames.size()) {
            return {BackendError::kOk, codec::dglz2::Status::kInvalid};
        }
        std::uint64_t estimate = job.tables.size() * 256 * (sizeof(std::uint16_t) + sizeof(std::uint32_t));
        for (const codec::dglz2::EncodeFrameJob& item : job.frames) {
            estimate += item.symbols.size() + 4 + 8ull * job.lanes + 2ull * item.symbols.size();
        }
        if (!budget_allows(estimate)) {
            return {BackendError::kDeclined, codec::dglz2::Status::kOk};
        }

        const DeviceGuard guard(device_);
        std::vector<RansEncodeInput> plain_inputs;
        std::vector<std::size_t> plain_positions;
        std::vector<RansEncodeLitInput> lit_inputs;
        std::vector<std::size_t> lit_positions;
        const ContextModel* lit_model = nullptr;
        for (std::size_t index = 0; index < job.frames.size(); ++index) {
            const codec::dglz2::EncodeFrameJob& item = job.frames[index];
            if (item.symbols.empty() ||
                item.symbols.size() > std::numeric_limits<std::uint32_t>::max()) {
                return {BackendError::kOk, codec::dglz2::Status::kInvalid};
            }
            if (item.context != nullptr) {
                if (lit_model != nullptr && lit_model != item.context) {
                    return {BackendError::kDeclined, codec::dglz2::Status::kOk};
                }
                if (!lit_supported(*item.context)) {
                    // Order-1 contexts beyond the shared-memory budget: the CPU
                    // finishes this block.
                    return {BackendError::kDeclined, codec::dglz2::Status::kOk};
                }
                lit_model = item.context;
                RansEncodeLitInput input;
                input.symbols = item.symbols;
                input.out_offset = item.out_offset;
                lit_inputs.push_back(input);
                lit_positions.push_back(index);
            } else {
                if (item.table_index >= job.tables.size()) {
                    return {BackendError::kOk, codec::dglz2::Status::kInvalid};
                }
                RansEncodeInput input;
                input.symbols = item.symbols;
                input.out_offset = item.out_offset;
                input.table_index = item.table_index;
                plain_inputs.push_back(input);
                plain_positions.push_back(index);
            }
        }

        if (!plain_inputs.empty()) {
            const std::vector<std::uint16_t> frequency = gather_tables(job.tables);
            auto stats = rans_encode_frames(frequency.data(),
                                            static_cast<std::uint32_t>(job.tables.size()),
                                            job.lanes, plain_inputs, payload_out, stream_,
                                            workspace_);
            if (!stats) {
                return to_encode_failure(stats.error());
            }
            for (std::size_t index = 0; index < plain_inputs.size(); ++index) {
                std::uint32_t size = 0;
                if (!frame_size(payload_out, plain_inputs[index].out_offset, job.lanes, size)) {
                    return {BackendError::kOk, codec::dglz2::Status::kInvalid};
                }
                job.written[plain_positions[index]] = size;
            }
        }

        if (!lit_inputs.empty()) {
            const PackedLit packed = pack_model(*lit_model);
            if (!packed.valid) {
                return {BackendError::kOk, codec::dglz2::Status::kInvalid};
            }
            auto stats =
                rans_encode_lit_frames(packed.model, job.lanes, lit_inputs, payload_out, stream_);
            if (!stats) {
                return to_encode_failure(stats.error());
            }
            for (std::size_t index = 0; index < lit_inputs.size(); ++index) {
                std::uint32_t size = 0;
                if (!frame_size(payload_out, lit_inputs[index].out_offset, job.lanes, size)) {
                    return {BackendError::kOk, codec::dglz2::Status::kInvalid};
                }
                job.written[lit_positions[index]] = size;
            }
        }

        metrics_.frames += job.frames.size();
        metrics_.raw_bytes += job.total_symbols;
        ++metrics_.accelerated_calls;
        return {BackendError::kOk, codec::dglz2::Status::kOk};
    }

    // Model building after the CPU parser: histograms and normalize on the
    // device, exactly the CPU rANS algorithm.
    [[nodiscard]] codec::dglz2::ModelOutcome build_models(
        const codec::dglz2::ModelJob& job, std::span<codec::rans::FrequencyTable> tables,
        codec::dglz2::LitTables& lit) override {
        using codec::dglz2::BackendError;
        using codec::dglz2::ModelOutcome;
        using codec::dglz2::Status;
        const std::lock_guard<std::mutex> lock(mutex_);
        ++metrics_.model_calls;
        if (job.streams.size() != kStreamCount || tables.size() != kStreamCount ||
            job.ctx_bits > 8) {
            // The CPU reference holds at most 2^8 contexts and rejects more
            // even when lit_ctx is off.
            return {BackendError::kOk, Status::kInvalid};
        }
        if (job.lit_ctx && job.ctx_bits > kMaxLitCtxBits) {
            // The LIT model kernels keep 2^3 context rows in shared memory;
            // more contexts are built by the CPU.
            return {BackendError::kDeclined, Status::kOk};
        }
        // Without lit_ctx the LIT stream is not context-modelled: no segment
        // histogram is needed and the segments are not validated (the CPU
        // reference ignores them too).
        const std::uint32_t lit_segment_count =
            job.lit_ctx ? static_cast<std::uint32_t>(job.lit_segments.size()) : 0u;
        if (job.lit_ctx) {
            // The per-segment counts must describe exactly the LIT stream:
            // a larger sum would read past it and a smaller one would build a
            // different model. The CPU reference rejects the same mismatch.
            std::uint64_t lit_segments_total = 0;
            for (const std::uint32_t raw : job.lit_segments) {
                lit_segments_total += raw;
            }
            if (lit_segments_total != job.streams[0].size()) {
                return {BackendError::kOk, Status::kInvalid};
            }
        }
        std::uint64_t stream_bytes = 0;
        for (const std::vector<std::byte>& stream : job.streams) {
            if (stream.size() > std::numeric_limits<std::uint32_t>::max()) {
                // The kernels address the streams with u32 sizes; the CPU can
                // still build the model for a larger one.
                return {BackendError::kDeclined, Status::kOk};
            }
            stream_bytes += stream.size();
        }
        const std::uint64_t segment_bytes =
            static_cast<std::uint64_t>(lit_segment_count) * sizeof(std::uint32_t);
        constexpr std::uint64_t kHistogramBytes =
            2 * kStreamCount * 256 * sizeof(std::uint64_t);
        constexpr std::uint64_t kFrequencyBytes = 2 * kStreamCount * 256 * sizeof(std::uint16_t);
        const std::uint64_t estimate =
            stream_bytes + segment_bytes + kHistogramBytes + kFrequencyBytes;
        if (!budget_allows(estimate)) {
            return {BackendError::kDeclined, Status::kOk};
        }

        const DeviceGuard guard(device_);
        const std::size_t stream_offset = 0;
        const std::size_t segment_offset = align_up(stream_offset + stream_bytes);
        const std::size_t histogram_offset = align_up(segment_offset + segment_bytes);
        const std::size_t frequency_offset = align_up(histogram_offset + kHistogramBytes);
        const std::size_t error_offset = align_up(frequency_offset + kFrequencyBytes);
        const std::size_t total_bytes = error_offset + align_up(sizeof(std::uint32_t));
        core::Result<DeviceBuffer, core::ResourceError> scratch =
            DeviceBuffer::allocate(total_bytes);
        if (!scratch) {
            return {BackendError::kOutOfMemory, Status::kOk};
        }
        DeviceBuffer buffer = std::move(scratch).value();
        // Declared after the buffer so an early return drains the stream
        // before the buffer is freed (the same guard order as rans_lit.cpp).
        StreamDrain drain(stream_.handle());
        auto* const base = static_cast<std::uint8_t*>(buffer.data());
        auto* const stream_data = reinterpret_cast<std::uint8_t*>(base + stream_offset);
        auto* const segments = reinterpret_cast<std::uint32_t*>(base + segment_offset);
        auto* const stream_histogram = reinterpret_cast<std::uint64_t*>(base + histogram_offset);
        auto* const context_histogram = stream_histogram + kStreamCount * 256;
        auto* const stream_freq = reinterpret_cast<std::uint16_t*>(base + frequency_offset);
        auto* const context_freq = stream_freq + kStreamCount * 256;
        auto* const error = reinterpret_cast<std::uint32_t*>(base + error_offset);

        std::uint64_t offset = 0;
        for (const std::vector<std::byte>& stream : job.streams) {
            if (!stream.empty()) {
                if (const core::Result<void, core::ResourceError> copied = copy_h2d_async(
                        stream_data + offset, stream.data(), stream.size(), stream_.handle());
                    !copied) {
                    return {BackendError::kDeviceError, Status::kOk};
                }
            }
            offset += stream.size();
        }
        if (segment_bytes > 0) {
            if (const core::Result<void, core::ResourceError> copied = copy_h2d_async(
                    segments, job.lit_segments.data(), static_cast<std::size_t>(segment_bytes),
                    stream_.handle());
                !copied) {
                return {BackendError::kDeviceError, Status::kOk};
            }
        }
        // Zero both the histograms and the frequency tables: an empty context
        // keeps a zero table (its presence bit must stay clear), and the
        // normalize kernel only writes contexts with samples.
        if (const cudaError_t status = cudaMemsetAsync(
                base + histogram_offset, 0,
                kHistogramBytes + kFrequencyBytes + sizeof(std::uint32_t), stream_.handle());
            status != cudaSuccess) {
            return {BackendError::kDeviceError, Status::kOk};
        }

        detail::RansModelLaunchArgs args;
        offset = 0;
        for (std::size_t index = 0; index < kStreamCount; ++index) {
            args.streams[index] = stream_data + offset;
            args.stream_sizes[index] = static_cast<std::uint32_t>(job.streams[index].size());
            offset += job.streams[index].size();
        }
        args.lit_segments = segments;
        args.lit_segment_count = lit_segment_count;
        // Without lit_ctx no LIT work is queued at all, so the kernels get 0:
        // the > 3 shift guards inside them then never rely on the decline.
        args.ctx_bits = job.lit_ctx ? job.ctx_bits : 0;
        args.stream_histogram = stream_histogram;
        args.context_histogram = context_histogram;
        args.stream_freq = stream_freq;
        args.context_freq = context_freq;
        args.error = error;
        args.stream = stream_.handle();
        if (const cudaError_t status = detail::rans_model_histogram_launch(args);
            status != cudaSuccess) {
            return {BackendError::kDeviceError, Status::kOk};
        }
        if (const cudaError_t status = detail::rans_model_normalize_launch(args);
            status != cudaSuccess) {
            return {BackendError::kDeviceError, Status::kOk};
        }
        if (const core::Result<void, core::ResourceError> synchronized = stream_.synchronize();
            !synchronized) {
            return {BackendError::kDeviceError, Status::kOk};
        }
        drain.dismiss();

        std::uint32_t normalize_error = 0;
        if (const core::Result<void, core::ResourceError> copied =
                copy_d2h(error, &normalize_error, sizeof(normalize_error));
            !copied) {
            return {BackendError::kDeviceError, Status::kOk};
        }
        if (normalize_error != 0) {
            return {BackendError::kOk, Status::kInvalid};  // a table could not be normalized
        }

        std::vector<std::uint16_t> frequencies(2 * kStreamCount * 256);
        if (const core::Result<void, core::ResourceError> copied = copy_d2h(
                stream_freq, frequencies.data(), kStreamCount * 256 * sizeof(std::uint16_t));
            !copied) {
            return {BackendError::kDeviceError, Status::kOk};
        }
        if (job.lit_ctx) {
            if (const core::Result<void, core::ResourceError> copied = copy_d2h(
                    context_freq, frequencies.data() + kStreamCount * 256,
                    kStreamCount * 256 * sizeof(std::uint16_t));
                !copied) {
                return {BackendError::kDeviceError, Status::kOk};
            }
        }

        for (std::size_t index = 0; index < kStreamCount; ++index) {
            tables[index] = codec::rans::FrequencyTable{};
            if (job.streams[index].empty()) {
                continue;
            }
            std::copy(frequencies.begin() + static_cast<std::ptrdiff_t>(index * 256),
                      frequencies.begin() + static_cast<std::ptrdiff_t>((index + 1) * 256),
                      tables[index].freq.begin());
            codec::rans::build_cum(tables[index].freq, tables[index].cum);
        }
        lit = codec::dglz2::LitTables{};
        lit.ctx_bits = job.ctx_bits;
        if (!job.lit_ctx) {
            // No context model: the CPU reference also stops after the
            // streaming tables, leaving `lit` empty but for ctx_bits.
            return {BackendError::kOk, Status::kOk};
        }
        const std::size_t context_count = std::size_t{1} << job.ctx_bits;
        lit.tables.resize(context_count);
        for (std::size_t context = 0; context < context_count; ++context) {
            const std::size_t base_index = kStreamCount * 256 + context * 256;
            std::uint32_t sum = 0;
            for (std::size_t symbol = 0; symbol < 256; ++symbol) {
                lit.tables[context].freq[symbol] = frequencies[base_index + symbol];
                sum += frequencies[base_index + symbol];
            }
            if (sum == 0) {
                continue;  // empty context: no table, the presence bit stays clear
            }
            lit.presence[context / 8] = static_cast<std::uint8_t>(
                lit.presence[context / 8] | (1u << (context % 8)));
            codec::rans::build_cum(lit.tables[context].freq, lit.tables[context].cum);
        }
        return {BackendError::kOk, Status::kOk};
    }

    [[nodiscard]] Metrics take_metrics() noexcept override {
        const std::lock_guard<std::mutex> lock(mutex_);
        const Metrics result = metrics_;
        metrics_ = Metrics{};
        return result;
    }

private:
    [[nodiscard]] bool budget_allows(std::uint64_t bytes) const noexcept {
        if (vram_budget_ == kUnlimitedVramBytes) {
            return true;
        }
        if (vram_budget_ == 0) {
            return false;  // zero is "no VRAM", never "unlimited"
        }
        return bytes <= vram_budget_;
    }

    // Contiguous 256-entry frequency tables as the rANS entry points expect
    // them. Streams without symbols keep a zero table in the codec; the rANS
    // layer rejects those, so they get a valid dummy instead (no frame ever
    // references them).
    [[nodiscard]] static std::vector<std::uint16_t> gather_tables(
        std::span<const codec::rans::FrequencyTable> tables) {
        std::vector<std::uint16_t> frequency(tables.size() * 256);
        for (std::size_t table = 0; table < tables.size(); ++table) {
            std::uint32_t sum = 0;
            for (std::size_t symbol = 0; symbol < 256; ++symbol) {
                const std::uint16_t value = tables[table].freq[symbol];
                frequency[table * 256 + symbol] = value;
                sum += value;
            }
            if (sum == 0) {
                frequency[table * 256] = static_cast<std::uint16_t>(kScale);
            }
        }
        return frequency;
    }

    // Host arena of a group of frames: the sum of their raw sizes.
    template <typename Frame>
    [[nodiscard]] static std::vector<std::byte> arena_of(const std::vector<Frame>& frames) {
        std::uint64_t total = 0;
        for (const Frame& frame : frames) {
            total += frame.raw_size;
        }
        return std::vector<std::byte>(static_cast<std::size_t>(total));
    }

    static void scatter(const std::vector<std::byte>& group,
                        const std::vector<RansFrameView>& views,
                        const std::vector<std::uint32_t>& targets,
                        std::span<std::byte> out) {
        for (std::size_t index = 0; index < views.size(); ++index) {
            std::copy(group.begin() + views[index].out_offset,
                      group.begin() + views[index].out_offset + views[index].raw_size,
                      out.begin() + targets[index]);
        }
    }

    // The serialised frame size: header plus the sum of the lane lengths.
    [[nodiscard]] static bool frame_size(std::span<const std::byte> payload,
                                        std::uint32_t out_offset, std::uint32_t lanes,
                                        std::uint32_t& size) {
        const std::size_t header_stride = 4 + 8 * static_cast<std::size_t>(lanes);
        if (out_offset > payload.size() || header_stride > payload.size() - out_offset) {
            return false;
        }
        std::uint64_t lane_total = 0;
        for (std::uint32_t lane = 0; lane < lanes; ++lane) {
            lane_total += load_u32_le(payload.data() + out_offset + 4 + 4 * lanes + 4 * lane);
        }
        const std::uint64_t total = header_stride + lane_total;
        if (total > std::numeric_limits<std::uint32_t>::max()) {
            return false;
        }
        size = static_cast<std::uint32_t>(total);
        return true;
    }

    [[nodiscard]] static std::uint32_t load_u32_le(const std::byte* data) {
        std::uint32_t value = 0;
        for (int index = 0; index < 4; ++index) {
            value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(data[index]))
                     << (8 * index);
        }
        return value;
    }

    // Packs the seam's context model into the compact LIT layout (present
    // contexts only, increasing order). The span of `model` points into
    // `tables`, which owns the storage.
    struct PackedLit {
        std::vector<std::uint16_t> tables;
        RansLitModel model;
        bool valid = true;  // false: the ContextModel is inconsistent
    };

    [[nodiscard]] static PackedLit pack_model(const ContextModel& model) {
        PackedLit packed;
        // Validate before reading: an inconsistent model would index past the
        // presence bitmap or the table span (and presence[0] would silently
        // truncate a larger bitmap).
        if (model.ctx_bits > kMaxLitCtxBits ||
            model.presence.size() <
                codec::dglz2::detail::lit_presence_size(model.ctx_bits) ||
            model.tables.size() < (std::size_t{1} << model.ctx_bits)) {
            packed.valid = false;
            return packed;
        }
        const std::size_t context_count = std::size_t{1} << model.ctx_bits;
        for (std::size_t context = 0; context < context_count; ++context) {
            if (codec::dglz2::detail::lit_present(model.presence.data(), context) == 0) {
                continue;
            }
            const codec::rans::FrequencyTable& table = model.tables[context];
            // The CPU path rejects a table whose cum does not match freq
            // (build_lut recomputes it); the GPU kernels trust cum, so an
            // inconsistent table would decode successfully to wrong bytes.
            std::uint32_t sum = 0;
            for (std::size_t symbol = 0; symbol < 256; ++symbol) {
                if (static_cast<std::uint32_t>(table.cum[symbol]) != sum) {
                    packed.valid = false;
                    return packed;
                }
                sum += table.freq[symbol];
            }
            if (sum != kScale) {
                packed.valid = false;
                return packed;
            }
            packed.tables.insert(packed.tables.end(), table.freq.begin(), table.freq.end());
        }
        packed.model.ctx_bits = model.ctx_bits;
        // The kernels take the presence mask of ctx_bits <= 3 as one byte.
        packed.model.presence = model.presence[0];
        packed.model.tables = packed.tables;
        return packed;
    }

    std::uint64_t vram_budget_ = kUnlimitedVramBytes;
    int device_ = -1;
    Stream stream_;          // null stream by default: a valid handle
    RansWorkspace workspace_;
    mutable std::mutex mutex_;  // serializes all public methods on a shared instance
    Metrics metrics_{};
};

}  // namespace

std::unique_ptr<codec::dglz2::Backend> make_cuda_entropy_backend(
    std::uint64_t vram_budget_bytes, int device_index) {
    return std::make_unique<CudaEntropyBackend>(vram_budget_bytes, device_index);
}

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
