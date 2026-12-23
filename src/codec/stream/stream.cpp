#include "digamma/codec/stream.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <utility>
#include <vector>

#include "digamma/codec/detail/stream/block_prefix.hpp"
#include "workspace.hpp"

namespace digamma::codec {
namespace {

using detail::stream::BlockPrefix;
using detail::stream::PrefixStatus;

// Codec ids of the .v6 codec table (the same values the umbrella header
// declares; the umbrella cannot be included from here without a cycle).
inline constexpr std::uint8_t kStoreId = dglz::kCodecStore;
inline constexpr std::uint8_t kDglzId = dglz::kCodecDglz;
inline constexpr std::uint8_t kDglz2Id = dglz2::kCodecDglz2;

[[nodiscard]] Status from_prefix_status(PrefixStatus status) noexcept {
    switch (status) {
        case PrefixStatus::kComplete:
        case PrefixStatus::kNeedMore:
            return Status::kOk;
        case PrefixStatus::kInvalid:
            return Status::kInvalid;
        case PrefixStatus::kUnsupported:
            return Status::kUnsupported;
    }
    return Status::kInvalid;
}

// Peak-memory cap of one decoded block, resolved from the stream limits: an
// explicit field value wins, kNoLimit falls back to the process-wide default
// and 0 disables the check.
[[nodiscard]] std::uint64_t decode_memory_cap(const StreamLimits& limits) noexcept {
    return limits.max_decode_memory == kNoLimit ? decode_memory_limit()
                                                : limits.max_decode_memory;
}

}  // namespace

void set_decode_memory_limit(std::uint64_t bytes) noexcept {
    dglz2::set_process_decode_memory_limit(bytes);
}

std::uint64_t decode_memory_limit() noexcept {
    return dglz2::process_decode_memory_limit();
}

// --- CompressStream ---------------------------------------------------------

CompressStream::CompressStream(std::uint32_t block_size, StreamLimits limits) noexcept
    : limits_(limits), block_size_(block_size) {
    if (block_size == 0 || block_size > limits.max_block_size ||
        block_size > v1_config_.max_block_size || !ok(v1_config_.validate())) {
        status_ = Status::kInvalid;
    }
}

CompressStream::CompressStream(const dglz::Config& config, std::uint32_t block_size,
                               StreamLimits limits) noexcept
    : codec_id_(kDglzId), limits_(limits), v1_config_(config), block_size_(block_size) {
    if (block_size == 0 || block_size > limits.max_block_size || block_size > config.max_block_size ||
        !ok(config.validate())) {
        status_ = Status::kInvalid;
    }
}

CompressStream::CompressStream(const dglz2::Config& config, std::uint32_t block_size,
                               StreamLimits limits) noexcept
    : codec_id_(kDglz2Id), limits_(limits), v2_config_(config), block_size_(block_size) {
    if (block_size == 0 || block_size > limits.max_block_size || block_size > config.max_block_size ||
        !ok(config.validate())) {
        status_ = Status::kInvalid;
    }
}

CompressStream::CompressStream(CompressStream&& other) noexcept
    : codec_id_(other.codec_id_),
      limits_(other.limits_),
      v1_config_(other.v1_config_),
      v2_config_(other.v2_config_),
      status_(other.status_),
      block_size_(other.block_size_),
      in_(std::move(other.in_)),
      out_(std::move(other.out_)),
      pending_uncompressed_(other.pending_uncompressed_),
      have_pending_(other.have_pending_),
      finished_(other.finished_),
      total_in_(other.total_in_),
      total_out_(other.total_out_) {
    other.reset_state();
}

CompressStream& CompressStream::operator=(CompressStream&& other) noexcept {
    if (this != &other) {
        codec_id_ = other.codec_id_;
        limits_ = other.limits_;
        v1_config_ = other.v1_config_;
        v2_config_ = other.v2_config_;
        status_ = other.status_;
        block_size_ = other.block_size_;
        in_ = std::move(other.in_);
        out_ = std::move(other.out_);
        pending_uncompressed_ = other.pending_uncompressed_;
        have_pending_ = other.have_pending_;
        finished_ = other.finished_;
        total_in_ = other.total_in_;
        total_out_ = other.total_out_;
        other.reset_state();
    }
    return *this;
}

void CompressStream::reset_state() noexcept {
    in_.clear();
    out_.clear();
    pending_uncompressed_ = 0;
    have_pending_ = false;
    finished_ = false;
    total_in_ = 0;
    total_out_ = 0;
}

Status CompressStream::fail(Status status) noexcept {
    if (status_ == Status::kOk) {
        status_ = status;
    }
    return status_;
}

Status CompressStream::encode_pending() noexcept {
    if (in_.empty()) {
        return Status::kOk;
    }
    Result result{Status::kInvalid, {}};
    try {
        if (codec_id_ == kDglzId) {
            result = dglz::compress(std::span<const std::byte>(in_), v1_config_);
        } else if (codec_id_ == kDglz2Id) {
            result = dglz2::compress(std::span<const std::byte>(in_), v2_config_);
        } else {
            return fail(Status::kUnsupported);
        }
    } catch (...) {
        // The codec contract says it does not throw; if it ever does, report
        // it instead of letting the exception cross this noexcept boundary.
        return fail(Status::kOutOfMemory);
    }
    if (!result.ok()) {
        return fail(result.status);
    }
    if (limits_.max_block_payload != kNoLimit && result.bytes.size() > limits_.max_block_payload) {
        return fail(Status::kInvalid);
    }
    if (limits_.max_total_out != kNoLimit && result.bytes.size() > limits_.max_total_out - total_out_) {
        return fail(Status::kInvalid);
    }
    out_ = std::move(result.bytes);
    total_out_ += out_.size();
    pending_uncompressed_ = static_cast<std::uint32_t>(in_.size());
    have_pending_ = true;
    in_.clear();
    return Status::kOk;
}

Status CompressStream::push(std::span<const std::byte> data, std::size_t& consumed) noexcept {
    consumed = 0;
    if (status_ != Status::kOk) {
        return status_;
    }
    if (finished_) {
        return Status::kInvalid;
    }
    if (have_pending_) {
        return Status::kOk;  // drain the block first
    }
    std::size_t offset = 0;
    while (offset < data.size()) {
        const std::size_t room = block_size_ - in_.size();
        const std::size_t take = std::min(room, data.size() - offset);
        if (limits_.max_total_in != kNoLimit && take > limits_.max_total_in - total_in_) {
            consumed = offset;
            return fail(Status::kInvalid);
        }
        try {
            in_.insert(in_.end(), data.data() + offset, data.data() + offset + take);
        } catch (...) {
            consumed = offset;
            return fail(Status::kOutOfMemory);
        }
        total_in_ += take;
        offset += take;
        if (in_.size() == block_size_) {
            const Status encoded = encode_pending();
            if (!ok(encoded)) {
                consumed = offset;
                return encoded;
            }
            break;
        }
    }
    consumed = offset;
    return Status::kOk;
}

Status CompressStream::flush() noexcept {
    if (status_ != Status::kOk) {
        return status_;
    }
    if (finished_) {
        return Status::kInvalid;
    }
    if (have_pending_) {
        return Status::kInvalid;
    }
    if (in_.empty()) {
        return Status::kOk;
    }
    return encode_pending();
}

Status CompressStream::finish() noexcept {
    if (status_ != Status::kOk) {
        return status_;
    }
    if (finished_) {
        return Status::kOk;
    }
    if (have_pending_) {
        return Status::kInvalid;
    }
    const Status flushed = flush();
    if (!ok(flushed)) {
        return flushed;
    }
    if (limits_.expected_total_out != kNoLimit && total_out_ != limits_.expected_total_out) {
        return fail(Status::kInvalid);
    }
    finished_ = true;
    return Status::kOk;
}

bool CompressStream::next(StreamBlock& block) noexcept {
    if (!have_pending_) {
        return false;
    }
    block.payload = std::span<const std::byte>(out_);
    block.uncompressed_size = pending_uncompressed_;
    have_pending_ = false;
    return true;
}

// --- DecompressStream -------------------------------------------------------

DecompressStream::DecompressStream(std::uint8_t codec_id, std::span<const std::byte> params,
                                   StreamLimits limits) noexcept
    : codec_id_(codec_id), limits_(limits) {
    switch (codec_id) {
        case kStoreId:
            if (!params.empty()) {
                status_ = Status::kInvalid;
            }
            break;
        case kDglzId: {
            const Status parsed = dglz::decode_params(params, v1_params_);
            if (!ok(parsed)) {
                status_ = parsed;
            }
            break;
        }
        case kDglz2Id: {
            const Status parsed = dglz2::decode_params(params, v2_params_);
            if (!ok(parsed)) {
                status_ = parsed;
            }
            break;
        }
        default:
            status_ = Status::kUnsupported;
            break;
    }
}

DecompressStream::DecompressStream(const dglz::CodecParams& params, StreamLimits limits) noexcept
    : codec_id_(kDglzId), limits_(limits), v1_params_(params) {
    if (params.version != dglz::kCodecParamsVersion) {
        status_ = Status::kUnsupported;
    } else if (!params.valid()) {
        status_ = Status::kInvalid;
    }
}

DecompressStream::DecompressStream(const dglz2::CodecParams& params, StreamLimits limits) noexcept
    : codec_id_(kDglz2Id), limits_(limits), v2_params_(params) {
    if (!dglz2::is_supported_params_version(params.version)) {
        status_ = Status::kUnsupported;
    } else if (!params.valid()) {
        status_ = Status::kInvalid;
    } else if (params.dist_mode != 0) {
        status_ = Status::kUnsupported;
    }
}

DecompressStream::DecompressStream(DecompressStream&& other) noexcept
    : codec_id_(other.codec_id_),
      limits_(other.limits_),
      v1_params_(other.v1_params_),
      v2_params_(other.v2_params_),
      status_(other.status_),
      in_(std::move(other.in_)),
      needed_total_(other.needed_total_),
      pending_size_(other.pending_size_),
      have_pending_(other.have_pending_),
      finished_(other.finished_),
      total_in_(other.total_in_),
      total_out_(other.total_out_) {
    other.reset_state();
}

DecompressStream& DecompressStream::operator=(DecompressStream&& other) noexcept {
    if (this != &other) {
        codec_id_ = other.codec_id_;
        limits_ = other.limits_;
        v1_params_ = other.v1_params_;
        v2_params_ = other.v2_params_;
        status_ = other.status_;
        in_ = std::move(other.in_);
        needed_total_ = other.needed_total_;
        pending_size_ = other.pending_size_;
        have_pending_ = other.have_pending_;
        finished_ = other.finished_;
        total_in_ = other.total_in_;
        total_out_ = other.total_out_;
        other.reset_state();
    }
    return *this;
}

void DecompressStream::reset_state() noexcept {
    in_.clear();
    needed_total_ = 0;
    pending_size_ = 0;
    have_pending_ = false;
    finished_ = false;
    total_in_ = 0;
    total_out_ = 0;
}

Status DecompressStream::fail(Status status) noexcept {
    if (status_ == Status::kOk) {
        status_ = status;
    }
    return status_;
}

dglz::Config DecompressStream::v1_config() const noexcept {
    dglz::Config config;
    config.lanes = v1_params_.lanes;
    config.segment_shift = v1_params_.segment_shift;
    config.max_window = v1_params_.window == 0 ? lz::kMaxWindow : v1_params_.window;
    config.max_block_size = limits_.max_block_size;
    return config;
}

Status DecompressStream::begin_pending(std::uint32_t uncompressed_size) noexcept {
    if (limits_.max_total_out != kNoLimit && uncompressed_size > limits_.max_total_out - total_out_) {
        return fail(Status::kInvalid);
    }
    pending_size_ = uncompressed_size;
    have_pending_ = true;
    needed_total_ = 0;
    return Status::kOk;
}

Status DecompressStream::scan_prefix() noexcept {
    BlockPrefix prefix;
    if (codec_id_ == kDglzId) {
        prefix = detail::stream::scan_dglz(in_, v1_params_, limits_.max_block_size);
    } else {
        prefix = detail::stream::scan_dglz2(in_, v2_params_, limits_.max_block_size);
    }
    if (prefix.status == PrefixStatus::kNeedMore) {
        needed_total_ = prefix.needed_total;
        if (needed_total_ > limits_.max_block_payload) {
            return fail(Status::kInvalid);
        }
        return Status::kOk;
    }
    if (prefix.status == PrefixStatus::kComplete) {
        if (prefix.payload_size != in_.size()) {
            // The scanner reported completion before the whole buffer: it
            // never does that for the bytes it was given.
            return fail(Status::kInvalid);
        }
        return begin_pending(prefix.uncompressed_size);
    }
    return fail(from_prefix_status(prefix.status));
}

Status DecompressStream::push(std::span<const std::byte> data, std::size_t& consumed) noexcept {
    consumed = 0;
    if (status_ != Status::kOk) {
        return status_;
    }
    if (finished_) {
        return Status::kInvalid;
    }
    if (have_pending_) {
        return Status::kOk;  // drain the block first
    }
    if (codec_id_ == kStoreId) {
        // STORE is not self-delimiting: its blocks go through push_block().
        return Status::kUnsupported;
    }
    std::size_t offset = 0;
    for (;;) {
        if (needed_total_ <= in_.size()) {
            const Status scanned = scan_prefix();
            if (!ok(scanned)) {
                consumed = offset;
                return scanned;
            }
            if (have_pending_) {
                break;
            }
        }
        if (offset == data.size()) {
            break;
        }
        const std::uint64_t missing = needed_total_ - in_.size();
        const std::size_t take = static_cast<std::size_t>(
            std::min<std::uint64_t>(missing, data.size() - offset));
        if (limits_.max_total_in != kNoLimit && take > limits_.max_total_in - total_in_) {
            consumed = offset;
            return fail(Status::kInvalid);
        }
        try {
            in_.insert(in_.end(), data.data() + offset, data.data() + offset + take);
        } catch (...) {
            consumed = offset;
            return fail(Status::kOutOfMemory);
        }
        total_in_ += take;
        offset += take;
    }
    consumed = offset;
    return Status::kOk;
}

Status DecompressStream::push_block(std::span<const std::byte> payload,
                                    std::uint32_t uncompressed_size) noexcept {
    if (status_ != Status::kOk) {
        return status_;
    }
    if (finished_) {
        return Status::kInvalid;
    }
    if (have_pending_) {
        return Status::kInvalid;
    }
    if (!in_.empty()) {
        // A partial inline block is buffered: mixing it with a declared block
        // would silently drop those bytes.
        return Status::kInvalid;
    }
    if (uncompressed_size > limits_.max_block_size) {
        return fail(Status::kInvalid);
    }
    if (limits_.max_block_payload != kNoLimit && payload.size() > limits_.max_block_payload) {
        return fail(Status::kInvalid);
    }
    if (limits_.max_total_in != kNoLimit && payload.size() > limits_.max_total_in - total_in_) {
        return fail(Status::kInvalid);
    }
    if (codec_id_ == kStoreId) {
        if (payload.size() != uncompressed_size) {
            return fail(Status::kInvalid);
        }
    } else {
        const BlockPrefix prefix = codec_id_ == kDglzId
                                       ? detail::stream::scan_dglz(payload, v1_params_, limits_.max_block_size)
                                       : detail::stream::scan_dglz2(payload, v2_params_, limits_.max_block_size);
        if (prefix.status == PrefixStatus::kNeedMore) {
            return fail(Status::kTruncated);
        }
        if (prefix.status != PrefixStatus::kComplete) {
            return fail(from_prefix_status(prefix.status));
        }
        if (prefix.payload_size != payload.size()) {
            return fail(Status::kCorrupt);  // bytes after the declared block
        }
        if (prefix.uncompressed_size != uncompressed_size) {
            return fail(Status::kInvalid);
        }
    }
    try {
        in_.assign(payload.begin(), payload.end());
    } catch (...) {
        return fail(Status::kOutOfMemory);
    }
    total_in_ += payload.size();
    return begin_pending(uncompressed_size);
}

Status DecompressStream::next(std::span<std::byte> out, std::size_t& written) noexcept {
    written = 0;
    if (status_ != Status::kOk) {
        return status_;
    }
    if (!have_pending_) {
        return Status::kOk;
    }
    if (out.size() < pending_size_) {
        written = pending_size_;
        return Status::kInvalid;  // retry with a larger buffer; the stream is intact
    }
    Status result = Status::kOk;
    switch (codec_id_) {
        case kStoreId:
            if (in_.size() != pending_size_) {
                result = Status::kInvalid;
            } else if (pending_size_ != 0) {
                std::memmove(out.data(), in_.data(), pending_size_);
            }
            break;
        case kDglzId:
            result = dglz::decompress_into(in_, out.first(pending_size_), v1_config());
            break;
        case kDglz2Id:
            result = dglz2::decompress_into_limited(in_, out.first(pending_size_), v2_params_,
                                                   limits_.max_block_size,
                                                   decode_memory_cap(limits_));
            break;
        default:
            result = Status::kUnsupported;
            break;
    }
    if (!ok(result)) {
        return fail(result);
    }
    written = pending_size_;
    total_out_ += pending_size_;
    have_pending_ = false;
    pending_size_ = 0;
    in_.clear();
    return Status::kOk;
}

Status DecompressStream::finish() noexcept {
    if (status_ != Status::kOk) {
        return status_;
    }
    if (finished_) {
        return Status::kOk;
    }
    if (have_pending_) {
        return Status::kInvalid;  // drain the block first
    }
    if (!in_.empty()) {
        return fail(Status::kTruncated);  // the stream ends inside a block
    }
    if (limits_.expected_total_out != kNoLimit && total_out_ != limits_.expected_total_out) {
        return fail(Status::kInvalid);
    }
    finished_ = true;
    return Status::kOk;
}

// --- BatchDecoder -----------------------------------------------------------

BatchDecoder::BatchDecoder(StreamLimits limits) noexcept : limits_(limits) {}

BatchItemResult BatchDecoder::decode_one(const BatchBlock& block, std::span<std::byte> out,
                                         dglz2::DecodeWorkspace* workspace) noexcept {
    const std::uint32_t expected = block.expected_size;
    if (expected > limits_.max_block_size) {
        return {Status::kInvalid, 0};
    }
    if (limits_.max_block_payload != kNoLimit && block.payload.size() > limits_.max_block_payload) {
        return {Status::kInvalid, 0};
    }
    if (out.size() < expected) {
        return {Status::kInvalid, expected};
    }
    switch (block.codec_id) {
        case kStoreId: {
            if (!block.params.empty()) {
                return {Status::kInvalid, 0};  // STORE carries no parameters
            }
            if (block.payload.size() != expected) {
                return {Status::kInvalid, 0};
            }
            if (expected != 0) {
                std::memmove(out.data(), block.payload.data(), expected);
            }
            return {Status::kOk, expected};
        }
        case kDglzId: {
            dglz::CodecParams params;
            if (!block.params.empty()) {
                const Status parsed = dglz::decode_params(block.params, params);
                if (!ok(parsed)) {
                    return {parsed, 0};
                }
            }
            dglz::Config config;
            config.lanes = params.lanes;
            config.segment_shift = params.segment_shift;
            config.max_window = params.window == 0 ? lz::kMaxWindow : params.window;
            config.max_block_size = limits_.max_block_size;
            const Status decoded = dglz::decompress_into(block.payload, out.first(expected), config);
            return {decoded, ok(decoded) ? std::size_t{expected} : std::size_t{0}};
        }
        case kDglz2Id: {
            dglz2::CodecParams params;
            if (!block.params.empty()) {
                const Status parsed = dglz2::decode_params(block.params, params);
                if (!ok(parsed)) {
                    return {parsed, 0};
                }
            }
            const Status decoded = dglz2::decompress_into_limited(
                block.payload, out.first(expected), params, limits_.max_block_size,
                decode_memory_cap(limits_), workspace);
            return {decoded, ok(decoded) ? std::size_t{expected} : std::size_t{0}};
        }
        default:
            return {Status::kUnsupported, 0};
    }
}

Status BatchDecoder::decode(std::span<const BatchBlock> blocks,
                            std::span<std::span<std::byte>> outputs,
                            std::span<BatchItemResult> results) noexcept {
    // One workspace for the whole call: even without an external one the
    // blocks of this batch reuse each other's buffers.
    dglz2::DecodeWorkspace workspace;
    return decode_blocks(blocks, outputs, results, &workspace);
}

Status BatchDecoder::decode(std::span<const BatchBlock> blocks,
                            std::span<std::span<std::byte>> outputs,
                            std::span<BatchItemResult> results,
                            dglz2::DecodeWorkspace& workspace) noexcept {
    return decode_blocks(blocks, outputs, results, &workspace);
}

Status BatchDecoder::decode_blocks(std::span<const BatchBlock> blocks,
                                   std::span<std::span<std::byte>> outputs,
                                   std::span<BatchItemResult> results,
                                   dglz2::DecodeWorkspace* workspace) noexcept {
    if (results.size() < blocks.size()) {
        return Status::kInvalid;  // nowhere to report the per-block outcome
    }
    Status overall = Status::kOk;
    for (std::size_t index = 0; index < blocks.size(); ++index) {
        const BatchItemResult item =
            index < outputs.size() ? decode_one(blocks[index], outputs[index], workspace)
                                   : BatchItemResult{Status::kInvalid, 0};
        results[index] = item;
        if (overall == Status::kOk && item.status != Status::kOk) {
            overall = item.status;
        }
    }
    return overall;
}

Status decode_batch(std::span<const BatchBlock> blocks, std::span<std::span<std::byte>> outputs,
                    std::span<BatchItemResult> results, StreamLimits limits) noexcept {
    BatchDecoder decoder(limits);
    return decoder.decode(blocks, outputs, results);
}

}  // namespace digamma::codec
