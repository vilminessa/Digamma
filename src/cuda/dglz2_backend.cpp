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
#include <span>
#include <utility>
#include <vector>

#include <cuda_runtime.h>

#include "digamma/cuda/rans.hpp"
#include "digamma/cuda/rans_lit.hpp"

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

// Saves the current device and restores it on exit.
class DeviceGuard {
public:
    explicit DeviceGuard(int device) : device_(device) {
        if (device_ < 0 || cudaGetDevice(&previous_) != cudaSuccess) {
            return;
        }
        if (previous_ == device_) {
            return;
        }
        active_ = cudaSetDevice(device_) == cudaSuccess;
    }
    ~DeviceGuard() {
        if (active_) {
            cudaSetDevice(previous_);
        }
    }
    DeviceGuard(const DeviceGuard&) = delete;
    DeviceGuard& operator=(const DeviceGuard&) = delete;

private:
    int device_ = -1;
    int previous_ = -1;
    bool active_ = false;
};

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

[[nodiscard]] BackendError to_backend_error(core::ResourceError error) noexcept {
    return error == core::ResourceError::kOutOfMemory ? BackendError::kOutOfMemory
                                                      : BackendError::kDeviceError;
}

class CudaEntropyBackend final : public codec::dglz2::Backend {
public:
    CudaEntropyBackend(std::uint64_t vram_budget, int device)
        : vram_budget_(vram_budget), device_(device) {}

    [[nodiscard]] const char* name() const noexcept override { return "cuda"; }

    [[nodiscard]] DecodeOutcome decode(const DecodeJob& job,
                                       std::span<std::byte> out) override {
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
        std::vector<RansDecodeLitInput> lit_inputs;
        std::vector<std::uint32_t> lit_targets;
        const ContextModel* lit_model = nullptr;
        for (const codec::dglz2::DecodeFrameJob& item : job.frames) {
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
                lit_model = item.context;
                RansDecodeLitInput input;
                input.frame = item.frame;
                input.raw_size = item.raw_size;
                input.out_offset = item.out_offset;
                lit_inputs.push_back(input);
                lit_targets.push_back(item.out_offset);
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
            }
        }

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
                return {to_backend_error(stats.error()), codec::dglz2::Status::kOk};
            }
            if (stats.value().status != RansStatus::kOk) {
                return {BackendError::kOk, to_codec_status(stats.value().status)};
            }
            scatter(group, plain_views, plain_targets, out);
        }

        if (!lit_inputs.empty()) {
            const PackedLit packed = pack_model(*lit_model);
            std::vector<std::byte> group = arena_of(lit_inputs);
            std::uint32_t running = 0;
            for (RansDecodeLitInput& input : lit_inputs) {
                input.out_offset = running;
                running += input.raw_size;
            }
            auto stats =
                rans_decode_lit_frames(packed.model, job.lanes, lit_inputs, group, stream_);
            if (!stats) {
                return {to_backend_error(stats.error()), codec::dglz2::Status::kOk};
            }
            if (stats.value().status != RansStatus::kOk) {
                return {BackendError::kOk, to_codec_status(stats.value().status)};
            }
            std::uint32_t offset = 0;
            for (std::size_t index = 0; index < lit_inputs.size(); ++index) {
                std::copy(group.begin() + offset, group.begin() + offset + lit_inputs[index].raw_size,
                          out.begin() + lit_targets[index]);
                offset += lit_inputs[index].raw_size;
            }
        }

        metrics_.frames += job.frames.size();
        metrics_.raw_bytes += job.total_raw;
        ++metrics_.accelerated_calls;
        return {BackendError::kOk, codec::dglz2::Status::kOk};
    }

    [[nodiscard]] EncodeOutcome encode(const EncodeJob& job,
                                       std::span<std::byte> payload_out) override {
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
                return {to_backend_error(stats.error()), codec::dglz2::Status::kOk};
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
            auto stats =
                rans_encode_lit_frames(packed.model, job.lanes, lit_inputs, payload_out, stream_);
            if (!stats) {
                return {to_backend_error(stats.error()), codec::dglz2::Status::kOk};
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

    [[nodiscard]] Metrics take_metrics() noexcept override {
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
    };

    [[nodiscard]] static PackedLit pack_model(const ContextModel& model) {
        PackedLit packed;
        const std::size_t context_count = std::size_t{1} << model.ctx_bits;
        for (std::size_t context = 0; context < context_count; ++context) {
            if (((static_cast<unsigned>(model.presence) >> context) & 1u) == 0u) {
                continue;
            }
            const codec::rans::FrequencyTable& table = model.tables[context];
            packed.tables.insert(packed.tables.end(), table.freq.begin(), table.freq.end());
        }
        packed.model.ctx_bits = model.ctx_bits;
        packed.model.presence = model.presence;
        packed.model.tables = packed.tables;
        return packed;
    }

    std::uint64_t vram_budget_ = kUnlimitedVramBytes;
    int device_ = -1;
    Stream stream_;          // null stream by default: a valid handle
    RansWorkspace workspace_;
    Metrics metrics_{};
};

}  // namespace

std::unique_ptr<codec::dglz2::Backend> make_cuda_entropy_backend(
    std::uint64_t vram_budget_bytes, int device_index) {
    return std::make_unique<CudaEntropyBackend>(vram_budget_bytes, device_index);
}

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
