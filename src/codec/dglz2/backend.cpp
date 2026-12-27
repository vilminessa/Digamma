// CPU reference implementation of the DGLZ2 entropy backend seam: the same
// rans::decode / decode_lit and rans::encode / encode_lit calls the codec made
// directly before the seam existed. It is also the fallback of every
// accelerated backend.

#include "digamma/codec/dglz2/backend.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <vector>

#include "digamma/codec/detail/dglz2/token_block.hpp"
#include "digamma/codec/detail/rans/model.hpp"
#include "digamma/codec/detail/rans/serialize.hpp"
#include "digamma/codec/rans/codec.hpp"
#include "rans_ctx.hpp"

namespace digamma::codec::dglz2 {
namespace {

constexpr std::size_t kStreamCount = 8;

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

// Expands the seam's context model into the CPU LitModel (tables plus the
// decode LUTs for ctx_bits <= 3 or the compact cum+coarse model above). The
// caller keeps it for the whole call: every LIT frame of one block shares the
// model.
[[nodiscard]] bool expand_context(const ContextModel& model, LitModel& lit) {
    if (model.ctx_bits > 8) {
        return false;  // LitModel holds at most 2^8 contexts
    }
    const std::size_t presence_bytes = detail::lit_presence_size(model.ctx_bits);
    const std::size_t context_count = detail::lit_context_count(model.ctx_bits);
    if (model.presence.size() < presence_bytes || model.tables.size() < context_count) {
        return false;
    }
    // The tables and LUTs may come from a previous block: overwrite them in
    // place (build_lut keeps the capacity) instead of resetting the vectors.
    lit.ctx_bits = model.ctx_bits;
    lit.presence.fill(0);
    for (std::size_t byte = 0; byte < presence_bytes; ++byte) {
        lit.presence[byte] = model.presence[byte];
    }
    lit.tables.resize(context_count);
    lit.luts.clear();
    lit.cum.clear();
    lit.coarse.clear();
    const bool compact = model.ctx_bits >= 4;
    if (compact) {
        lit.cum.assign(context_count * detail::kLitSymbols, 0);
        lit.coarse.assign(context_count * detail::kLitCoarseBuckets, 0);
    } else {
        lit.luts.resize(context_count);
    }
    for (std::size_t context = 0; context < context_count; ++context) {
        if (!lit.has_table(context)) {
            continue;
        }
        lit.tables[context] = model.tables[context];
        rans::build_cum(lit.tables[context].freq, lit.tables[context].cum);
        if (compact) {
            std::uint16_t* const cum = lit.cum.data() + context * detail::kLitSymbols;
            std::uint16_t* const coarse =
                lit.coarse.data() + context * detail::kLitCoarseBuckets;
            if (detail::lit_build_cum(lit.tables[context].freq.data(), cum) != rans::kScale) {
                return false;
            }
            detail::lit_build_coarse(cum, coarse);
        } else if (rans::build_lut(lit.tables[context], rans::kScale, lit.luts[context]) !=
                   rans::Status::kOk) {
            return false;
        }
    }
    return true;
}

// Reference model building: histogram, normalize and prefix sums of one
// stream.
[[nodiscard]] bool build_plain_table(std::span<const std::byte> stream,
                                     rans::FrequencyTable& table) {
    std::array<std::uint64_t, rans::kSymbols> histogram{};
    for (const std::byte value : stream) {
        ++histogram[std::to_integer<std::size_t>(value)];
    }
    if (rans::normalize(histogram, stream.size(), rans::kScale, table.freq) !=
        rans::Status::kOk) {
        return false;
    }
    rans::build_cum(table.freq, table.cum);
    return true;
}

// Visits every literal with its LIT context: the reference rule lives in
// detail::for_each_lit_context (lit_tables.hpp), shared with the codec.

class CpuEntropyBackend final : public Backend {
public:
    [[nodiscard]] const char* name() const noexcept override { return "cpu"; }

    [[nodiscard]] ModelOutcome build_models(const ModelJob& job,
                                           std::span<rans::FrequencyTable> tables,
                                           LitTables& lit) override {
        // The backend keeps shared scratch (LUTs, LIT model and buffer) and
        // metrics, so every public entry point is serialized on a shared
        // instance. The codec uses one instance per thread, so there is no
        // contention in production.
        const std::lock_guard<std::mutex> lock(mutex_);
        ++metrics_.model_calls;
        if (job.streams.size() != kStreamCount || tables.size() != kStreamCount ||
            job.ctx_bits > 8) {
            return {BackendError::kOk, Status::kInvalid};
        }
        for (std::size_t index = 0; index < kStreamCount; ++index) {
            tables[index] = rans::FrequencyTable{};
            if (job.streams[index].empty()) {
                continue;
            }
            if (!build_plain_table(job.streams[index], tables[index])) {
                return {BackendError::kOk, Status::kInvalid};
            }
        }

        lit = LitTables{};
        lit.ctx_bits = job.ctx_bits;
        if (!job.lit_ctx) {
            return {BackendError::kOk, Status::kOk};
        }
        // The per-segment literal counts must describe exactly the LIT stream.
        std::uint64_t lit_segments_total = 0;
        for (const std::uint32_t raw : job.lit_segments) {
            lit_segments_total += raw;
        }
        if (lit_segments_total != job.streams[0].size()) {
            return {BackendError::kOk, Status::kInvalid};
        }
        const std::size_t context_count = detail::lit_context_count(job.ctx_bits);
        // Heap: up to 256 contexts of 256 counters.
        std::vector<std::array<std::uint64_t, rans::kSymbols>> histogram(context_count);
        std::vector<std::uint64_t> totals(context_count, 0);
        detail::for_each_lit_context(
            job.streams[0], job.lit_segments, job.ctx_bits,
            [&histogram, &totals](std::uint8_t context, std::uint8_t value) {
                ++histogram[context][value];
                ++totals[context];
            });
        // The same deterministic selection as the codec's direct path.
        detail::lit_select_contexts(histogram, totals, job.ctx_bits, job.sparse_tables,
                                    lit.presence);
        lit.tables.resize(context_count);
        for (std::size_t context = 0; context < context_count; ++context) {
            if (detail::lit_present(lit.presence.data(), context) == 0) {
                continue;
            }
            if (rans::normalize(histogram[context], totals[context], rans::kScale,
                                lit.tables[context].freq) != rans::Status::kOk) {
                return {BackendError::kOk, Status::kInvalid};
            }
            rans::build_cum(lit.tables[context].freq, lit.tables[context].cum);
        }
        return {BackendError::kOk, Status::kOk};
    }

    [[nodiscard]] DecodeOutcome decode(const DecodeJob& job,
                                       std::span<std::byte> out) override {
        try {
            return decode_frames(job, out);
        } catch (const std::bad_alloc&) {
            // The seam reports failures as statuses, never as exceptions:
            // read_frame and the LIT decoder allocate.
            return {BackendError::kOk, Status::kOutOfMemory};
        }
    }

    [[nodiscard]] DecodeOutcome decode_frames(const DecodeJob& job,
                                              std::span<std::byte> out) {
        const std::lock_guard<std::mutex> lock(mutex_);
        ++metrics_.calls;
        if (job.lanes == 0 || job.lanes > rans::kMaxLanes || out.size() != job.total_raw) {
            return {BackendError::kOk, Status::kInvalid};
        }
        built_.fill(false);
        LitModel& lit_model = lit_model_;
        bool lit_built = false;
        const rans::CoderParams params;
        for (const DecodeFrameJob& item : job.frames) {
            if (item.out_offset > out.size() || item.raw_size > out.size() - item.out_offset) {
                return {BackendError::kOk, Status::kInvalid};
            }
            const std::span<std::byte> slice = out.subspan(item.out_offset, item.raw_size);
            const std::size_t max_output = out.size() - item.out_offset;

            rans::FrameView frame;
            std::size_t consumed = 0;
            const Status frame_status = from_rans_status(
                rans::read_frame(item.frame, job.lanes, frame, consumed));
            if (!ok(frame_status)) {
                return {BackendError::kOk, frame_status};
            }
            if (consumed != item.frame.size()) {
                return {BackendError::kOk, Status::kInvalid};
            }
            if (frame.raw_size != item.raw_size) {
                return {BackendError::kOk, Status::kCorrupt};
            }

            if (item.context != nullptr) {
                if (!lit_built) {
                    if (!expand_context(*item.context, lit_model)) {
                        return {BackendError::kOk, Status::kInvalid};
                    }
                    lit_built = true;
                }
                std::vector<std::byte>& decoded = lit_decoded_;
                const Status status =
                    decode_lit(frame.state, frame.lane_len, frame.payload, frame.raw_size,
                               max_output, lit_model, params, job.lanes, decoded);
                if (!ok(status)) {
                    return {BackendError::kOk, status};
                }
                std::copy(decoded.begin(), decoded.end(), slice.begin());
            } else {
                if (item.table_index >= job.tables.size()) {
                    return {BackendError::kOk, Status::kInvalid};
                }
                if (!built_[item.table_index]) {
                    if (rans::build_lut(job.tables[item.table_index], rans::kScale,
                                        luts_[item.table_index]) != rans::Status::kOk) {
                        return {BackendError::kOk, Status::kInvalid};
                    }
                    built_[item.table_index] = true;
                }
                const Status status = from_rans_status(
                    rans::decode_into(frame.state, frame.lane_len, frame.payload, frame.raw_size,
                                      max_output, luts_[item.table_index], params, job.lanes,
                                      slice));
                if (!ok(status)) {
                    return {BackendError::kOk, status};
                }
            }
        }

        metrics_.frames += job.frames.size();
        metrics_.raw_bytes += job.total_raw;
        ++metrics_.accelerated_calls;
        return {BackendError::kOk, Status::kOk};
    }

    [[nodiscard]] EncodeOutcome encode(const EncodeJob& job,
                                       std::span<std::byte> payload_out) override {
        try {
            return encode_frames(job, payload_out);
        } catch (const std::bad_alloc&) {
            // The seam reports failures as statuses, never as exceptions:
            // rans::encode and encode_lit allocate.
            return {BackendError::kOk, Status::kOutOfMemory};
        }
    }

    [[nodiscard]] EncodeOutcome encode_frames(const EncodeJob& job,
                                              std::span<std::byte> payload_out) {
        const std::lock_guard<std::mutex> lock(mutex_);
        ++metrics_.calls;
        if (job.lanes == 0 || job.lanes > rans::kMaxLanes ||
            job.written.size() != job.frames.size()) {
            return {BackendError::kOk, Status::kInvalid};
        }
        const rans::CoderParams params;
        LitModel lit_model;
        std::vector<rans::EncodeModel> lit_encode_models;
        bool lit_built = false;
        rans::EncoderOutput encoded;
        std::vector<std::byte> frame;
        for (std::size_t index = 0; index < job.frames.size(); ++index) {
            const EncodeFrameJob& item = job.frames[index];
            if (item.symbols.empty() ||
                item.symbols.size() > std::numeric_limits<std::uint32_t>::max()) {
                return {BackendError::kOk, Status::kInvalid};
            }
            Status status = Status::kInvalid;
            if (item.context != nullptr) {
                if (!lit_built) {
                    if (!expand_context(*item.context, lit_model)) {
                        return {BackendError::kOk, Status::kInvalid};
                    }
                    const std::size_t context_count =
                        detail::lit_context_count(lit_model.ctx_bits);
                    lit_encode_models.resize(context_count);
                    for (std::size_t context = 0; context < context_count; ++context) {
                        if (!lit_model.has_table(context)) {
                            continue;
                        }
                        if (rans::build_encode_model(lit_model.tables[context], params,
                                                     lit_encode_models[context]) !=
                            rans::Status::kOk) {
                            return {BackendError::kOk, Status::kInvalid};
                        }
                    }
                    lit_built = true;
                }
                status = encode_lit(item.symbols, lit_model, lit_encode_models, params, job.lanes,
                                   encoded);
            } else {
                if (item.table_index >= job.tables.size()) {
                    return {BackendError::kOk, Status::kInvalid};
                }
                status = from_rans_status(rans::encode(item.symbols, job.tables[item.table_index],
                                                       params, job.lanes, encoded));
            }
            if (!ok(status)) {
                return {BackendError::kOk, status};
            }
            if (rans::write_frame(encoded, static_cast<std::uint32_t>(item.symbols.size()),
                                  frame) != rans::Status::kOk) {
                return {BackendError::kOk, Status::kInvalid};
            }
            if (item.out_offset > payload_out.size() ||
                frame.size() > payload_out.size() - item.out_offset) {
                return {BackendError::kOk, Status::kInvalid};
            }
            std::copy(frame.begin(), frame.end(), payload_out.begin() + item.out_offset);
            job.written[index] = static_cast<std::uint32_t>(frame.size());
        }

        metrics_.frames += job.frames.size();
        metrics_.raw_bytes += job.total_symbols;
        ++metrics_.accelerated_calls;
        return {BackendError::kOk, Status::kOk};
    }

    [[nodiscard]] Metrics take_metrics() noexcept override {
        const std::lock_guard<std::mutex> lock(mutex_);
        const Metrics result = metrics_;
        metrics_ = Metrics{};
        return result;
    }

private:
    std::mutex mutex_;  // serializes all public methods on a shared instance
    Metrics metrics_{};
    std::array<rans::DecodeTable, 8> luts_{};  // one per DGLZ2 stream
    std::array<bool, 8> built_{};
    // Reused across calls: the LIT model and the decoded literal buffer keep
    // their capacity instead of being rebuilt for every block.
    LitModel lit_model_{};
    std::vector<std::byte> lit_decoded_;
};

// Reference block backend: the same decode_token_streams + reconstruct_into
// sequence the codec runs directly.
class CpuBlockBackend final : public BlockBackend {
public:
    [[nodiscard]] const char* name() const noexcept override { return "cpu"; }

    [[nodiscard]] BackendError decode(std::span<const BlockDecodeJob> blocks,
                                     std::span<std::byte> out,
                                     std::span<Status> statuses) override {
        // The decode itself uses only local buffers, so it runs concurrently on
        // a shared instance; only the metrics are guarded.
        {
            const std::lock_guard<std::mutex> lock(metrics_mutex_);
            ++metrics_.calls;
        }
        if (statuses.size() != blocks.size()) {
            return BackendError::kDeclined;  // malformed call: let the CPU path answer
        }
        std::uint64_t accelerated_blocks = 0;
        std::uint64_t raw_bytes = 0;
        std::vector<std::byte> reconstructed;
        for (std::size_t index = 0; index < blocks.size(); ++index) {
            const BlockDecodeJob& job = blocks[index];
            if (job.out_offset > out.size() || job.expected_size > out.size() - job.out_offset) {
                statuses[index] = Status::kInvalid;
                continue;
            }
            TokenBlock block;
            statuses[index] = decode_token_streams(job.payload, job.expected_size, job.params,
                                                   block, job.max_block_size);
            if (!ok(statuses[index])) {
                continue;
            }
            statuses[index] = reconstruct(block, job.params, reconstructed);
            if (!ok(statuses[index])) {
                continue;
            }
            std::copy(reconstructed.begin(), reconstructed.end(),
                      out.begin() + job.out_offset);
            ++accelerated_blocks;
            raw_bytes += job.expected_size;
        }
        if (accelerated_blocks != 0 || raw_bytes != 0) {
            const std::lock_guard<std::mutex> lock(metrics_mutex_);
            metrics_.accelerated_blocks += accelerated_blocks;
            metrics_.raw_bytes += raw_bytes;
        }
        return BackendError::kOk;
    }

    [[nodiscard]] BlockMetrics take_metrics() noexcept override {
        const std::lock_guard<std::mutex> lock(metrics_mutex_);
        const BlockMetrics result = metrics_;
        metrics_ = BlockMetrics{};
        return result;
    }

private:
    std::mutex metrics_mutex_;
    BlockMetrics metrics_{};
};

// Reference parse backend: the codec's own CPU parser, exactly the direct path
// compress() took before the seam. It never declines and never throws: an
// allocation failure of the parser is reported as kOutOfMemory.
class CpuParseBackend final : public ParseBackend {
public:
    [[nodiscard]] const char* name() const noexcept override { return "cpu"; }

    [[nodiscard]] ParseOutcome parse(const ParseJob& job,
                                     std::vector<Token>& tokens) override {
        try {
            {
                const std::lock_guard<std::mutex> lock(metrics_mutex_);
                ++metrics_.calls;
            }
            tokens = codec::dglz2::parse(job.data, job.options);
            {
                const std::lock_guard<std::mutex> lock(metrics_mutex_);
                metrics_.bytes += job.data.size();
                metrics_.tokens += tokens.size();
                ++metrics_.accelerated_calls;
            }
            return {BackendError::kOk, Status::kOk};
        } catch (const std::bad_alloc&) {
            return {BackendError::kOk, Status::kOutOfMemory};
        }
    }

    [[nodiscard]] ParseMetrics take_metrics() noexcept override {
        const std::lock_guard<std::mutex> lock(metrics_mutex_);
        const ParseMetrics result = metrics_;
        metrics_ = ParseMetrics{};
        return result;
    }

private:
    std::mutex metrics_mutex_;
    ParseMetrics metrics_{};
};

}  // namespace

std::unique_ptr<Backend> make_cpu_entropy_backend() {
    return std::make_unique<CpuEntropyBackend>();
}

std::unique_ptr<ParseBackend> make_cpu_parse_backend() {
    return std::make_unique<CpuParseBackend>();
}

std::unique_ptr<BlockBackend> make_cpu_block_backend() {
    return std::make_unique<CpuBlockBackend>();
}

}  // namespace digamma::codec::dglz2
