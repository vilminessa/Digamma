#include "digamma/codec/dglz/backend.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <vector>

#include "digamma/codec/detail/lz/streams.hpp"
#include "digamma/codec/rans/codec.hpp"
#include "digamma/codec/detail/rans/model.hpp"
#include "digamma/codec/detail/rans/serialize.hpp"

namespace digamma::codec::dglz {
namespace {

[[nodiscard]] Status from_rans_status(rans::Status status) noexcept {
    switch (status) {
        case rans::Status::kOk:
            return Status::kOk;
        case rans::Status::kTruncated:
            return Status::kTruncated;
        case rans::Status::kCorrupt:
            return Status::kCorrupt;
        case rans::Status::kInvalid:
            return Status::kInvalid;
        case rans::Status::kOutOfMemory:
            return Status::kOutOfMemory;
        case rans::Status::kUnsupported:
        default:
            return Status::kInvalid;
    }
}

// Reference backend: the per-frame read_frame + rANS decode loop of DGLZ v1.
class CpuRansBackend final : public RansBackend {
public:
    [[nodiscard]] const char* name() const noexcept override {
        return "cpu";
    }

    [[nodiscard]] RansDecodeOutcome decode(const RansDecodeJob& job,
                                           std::span<std::byte> out) override {
        try {
            return decode_frames(job, out);
        } catch (const std::bad_alloc&) {
            // The seam reports failures as statuses, never as exceptions:
            // read_frame allocates the per-lane state and length vectors.
            return {RansBackendError::kOk, Status::kOutOfMemory};
        }
    }

    [[nodiscard]] RansDecodeOutcome decode_frames(const RansDecodeJob& job,
                                                  std::span<std::byte> out) {
        {
            const std::lock_guard<std::mutex> lock(metrics_mutex_);
            ++metrics_.calls;
        }
        if (job.lanes == 0 || job.lanes > rans::kMaxLanes || job.tables.size() != lz::kStreamCount ||
            out.size() != job.total_raw) {
            // Malformed job: a data error, never kDeclined (the CPU backend
            // takes every job the decoder can build).
            return {RansBackendError::kOk, Status::kInvalid};
        }

        // Streams without symbols keep a zero table and no frame uses them, so
        // the LUTs are built lazily, on the first frame of each stream. Both
        // the tables and the flags are thread-local: a block reuses their
        // capacity instead of allocating again, while parallel extraction
        // workers sharing this instance never touch each other's scratch.
        thread_local std::array<rans::DecodeTable, lz::kStreamCount> luts;
        thread_local std::array<bool, lz::kStreamCount> built;
        built.fill(false);

        const rans::CoderParams params;
        for (const RansFrameJob& item : job.frames) {
            if (item.stream >= lz::kStreamCount) {
                return {RansBackendError::kOk, Status::kInvalid};
            }
            if (item.out_offset > out.size() || item.raw_size > out.size() - item.out_offset) {
                return {RansBackendError::kOk, Status::kInvalid};
            }
            if (!built[item.stream]) {
                if (rans::build_lut(job.tables[item.stream], rans::kScale, luts[item.stream]) !=
                    rans::Status::kOk) {
                    return {RansBackendError::kOk, Status::kInvalid};
                }
                built[item.stream] = true;
            }

            rans::FrameView frame;
            std::size_t consumed = 0;
            const Status frame_status =
                from_rans_status(rans::read_frame(item.frame, job.lanes, frame, consumed));
            if (!ok(frame_status)) {
                return {RansBackendError::kOk, frame_status};
            }
            if (frame.raw_size != item.raw_size) {
                return {RansBackendError::kOk, Status::kCorrupt};
            }

            // Decode straight into the block buffer: no per-frame scratch.
            const Status decode_status = from_rans_status(
                rans::decode_into(frame.state, frame.lane_len, frame.payload, frame.raw_size,
                                  out.size() - item.out_offset, luts[item.stream], params, job.lanes,
                                  out.subspan(item.out_offset, item.raw_size)));
            if (!ok(decode_status)) {
                return {RansBackendError::kOk, decode_status};
            }
        }

        {
            const std::lock_guard<std::mutex> lock(metrics_mutex_);
            metrics_.frames += job.frames.size();
            metrics_.raw_bytes += job.total_raw;
            ++metrics_.accelerated_calls;
        }
        return {RansBackendError::kOk, Status::kOk};
    }

    [[nodiscard]] RansBackendMetrics take_metrics() noexcept override {
        const std::lock_guard<std::mutex> lock(metrics_mutex_);
        const RansBackendMetrics result = metrics_;
        metrics_ = RansBackendMetrics{};
        return result;
    }

private:
    std::mutex metrics_mutex_;
    RansBackendMetrics metrics_{};
};

}  // namespace

std::unique_ptr<RansBackend> make_cpu_rans_backend() {
    return std::make_unique<CpuRansBackend>();
}

}  // namespace digamma::codec::dglz
