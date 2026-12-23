#pragma once

// Entropy backend seam of DGLZ2: the rANS stage of the plain streams and of
// the context-modelled LIT stream, for decode and encode. Only codec types
// appear here; an accelerator adapter implements it outside the codec (the CUDA
// one lives in digamma/cuda), so this header stays free of CUDA types.
//
// The CPU backend is the reference: for the same job an accelerated backend
// must produce the same bytes and the same statuses. A backend that cannot take
// a job returns kDeclined and the codec redoes the block on the CPU.

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "digamma/codec/dglz2/common.hpp"
#include "digamma/codec/dglz2/params.hpp"
#include "digamma/codec/detail/dglz2/parser.hpp"
#include "digamma/codec/rans/common.hpp"

namespace digamma::codec::dglz2 {

// Frequency models of one LIT block: table c belongs to context c (absent
// contexts keep a zero table), exactly like LitModel. `tables` has 2^ctx_bits
// entries and `presence` is the ceil(2^ctx_bits / 8)-byte bitmap of context 0
// first (32 bytes for ctx_bits = 8).
struct ContextModel {
    std::uint8_t ctx_bits = 0;
    std::span<const std::uint8_t> presence;
    std::span<const rans::FrequencyTable> tables;
};

// One entropy-coded slice of one (stream, segment).
struct DecodeFrameJob {
    std::uint32_t table_index = 0;          // plain streams: index into DecodeJob::tables
    // LIT with contexts: overrides table_index. Every LIT frame of one job
    // must share the same ContextModel; the codec builds exactly one per block
    // and a backend may expand it once and reuse it for the whole job.
    const ContextModel* context = nullptr;
    std::uint32_t raw_size = 0;
    std::uint32_t out_offset = 0;           // first output byte inside the job buffer
    std::span<const std::byte> frame;       // serialised frame
};

struct DecodeJob {
    std::uint32_t lanes = 0;
    std::span<const rans::FrequencyTable> tables;  // one per stream
    std::span<const DecodeFrameJob> frames;
    std::uint64_t total_raw = 0;  // sum of the frames' raw_size
};

// One segment to entropy-encode. `out_offset` is the slot of the serialised
// frame inside the payload buffer: u32 raw_size | state[lanes] | lane_len[lanes]
// | lane regions.
struct EncodeFrameJob {
    std::uint32_t table_index = 0;
    // LIT with contexts: as in DecodeFrameJob, every LIT frame of one job
    // shares this ContextModel.
    const ContextModel* context = nullptr;
    std::span<const std::byte> symbols;
    std::uint32_t out_offset = 0;
};

struct EncodeJob {
    std::uint32_t lanes = 0;
    std::span<const rans::FrequencyTable> tables;
    std::span<const EncodeFrameJob> frames;
    std::uint64_t total_symbols = 0;
    // Filled by encode(): the serialised size of every frame.
    std::span<std::uint32_t> written;
};

enum class BackendError : std::uint8_t {
    kOk = 0,
    kDeclined = 1,     // the backend does not take this job
    kDeviceError = 2,  // a device-side failure
    kOutOfMemory = 3,  // a device or staging allocation failed
};

// Result of one decode()/encode() call. `status` carries the data status when
// `error == kOk`; any other error lets the codec fall back to the CPU backend.
struct DecodeOutcome {
    BackendError error = BackendError::kOk;
    Status status = Status::kOk;
};

struct EncodeOutcome {
    BackendError error = BackendError::kOk;
    Status status = Status::kOk;
};

// Counters of one backend; take_metrics() returns them and resets them.
struct Metrics {
    std::uint64_t calls = 0;
    std::uint64_t accelerated_calls = 0;
    std::uint64_t frames = 0;
    std::uint64_t raw_bytes = 0;
    std::uint64_t model_calls = 0;  // build_models() calls
};

// One block's token streams plus the LIT configuration: the input of the
// model-building stage that follows the LZ parser. `lit_segments` holds the
// per-segment literal counts (the context chain restarts at every segment).
struct ModelJob {
    std::span<const std::vector<std::byte>> streams;  // eight token streams
    std::span<const std::uint32_t> lit_segments;
    std::uint8_t ctx_bits = 0;
    bool lit_ctx = false;
    // Whether the block may use sparse tables (the selection heuristic then
    // prices a table as min(512, 32 + 2K) instead of 512).
    bool sparse_tables = false;
};

// The LIT tables of a block: table c belongs to context c (absent contexts
// stay zero). Mirrors the codec's LitModel without its decoder LUTs; presence
// is the same 32-byte bitmap.
struct LitTables {
    std::uint8_t ctx_bits = 0;
    std::array<std::uint8_t, 32> presence{};
    std::vector<rans::FrequencyTable> tables;
};

// Result of one build_models() call.
struct ModelOutcome {
    BackendError error = BackendError::kOk;
    Status status = Status::kOk;
};

class Backend {
public:
    Backend() = default;
    Backend(const Backend&) = delete;
    Backend& operator=(const Backend&) = delete;
    virtual ~Backend() = default;

    [[nodiscard]] virtual const char* name() const noexcept = 0;

    // Builds the entropy models of one block from its token streams: one
    // table per non-empty stream and, when lit_ctx is set, one per LIT
    // context. `tables` has eight entries; `lit` is filled when lit_ctx is
    // set. The reference algorithm is the CPU normalize() of the rANS layer,
    // so an accelerated backend must produce exactly the same frequencies.
    [[nodiscard]] virtual ModelOutcome build_models(const ModelJob& job,
                                                    std::span<rans::FrequencyTable> tables,
                                                    LitTables& lit) = 0;

    // Decodes every frame of the job into `out`, which has exactly
    // job.total_raw bytes. Never writes outside it. Implementations must not
    // throw.
    [[nodiscard]] virtual DecodeOutcome decode(const DecodeJob& job,
                                              std::span<std::byte> out) = 0;

    // Encodes every frame into its slot of `payload_out` and fills
    // EncodeJob::written. Implementations must not throw.
    [[nodiscard]] virtual EncodeOutcome encode(const EncodeJob& job,
                                              std::span<std::byte> payload_out) = 0;

    [[nodiscard]] virtual Metrics take_metrics() noexcept = 0;
};

// The reference backend: rans::decode / decode_lit and rans::encode /
// encode_lit, exactly the direct path the codec used before the seam.
[[nodiscard]] std::unique_ptr<Backend> make_cpu_entropy_backend();

// --- LZ parse backend ------------------------------------------------------
// The LZ stage of the encoder: one block in, its token sequence out. The CPU
// parser is the reference; an accelerator may reproduce the same sequence on
// its device. A backend that cannot take a job returns kDeclined and the codec
// parses the block on the CPU.

// One block to parse: its bytes and the parser settings (Token and
// ParseOptions come from the parser header above).
struct ParseJob {
    std::span<const std::byte> data;
    ParseOptions options;
};

// Result of one parse() call. A declined or failed backend lets the codec fall
// back to the CPU parser.
struct ParseOutcome {
    BackendError error = BackendError::kOk;
    Status status = Status::kOk;
};

// Counters of one parse backend; take_metrics() returns them and resets them.
struct ParseMetrics {
    std::uint64_t calls = 0;
    std::uint64_t accelerated_calls = 0;
    std::uint64_t bytes = 0;
    std::uint64_t tokens = 0;
};

class ParseBackend {
public:
    ParseBackend() = default;
    ParseBackend(const ParseBackend&) = delete;
    ParseBackend& operator=(const ParseBackend&) = delete;
    virtual ~ParseBackend() = default;

    [[nodiscard]] virtual const char* name() const noexcept = 0;

    // Fills `tokens` with the exact CPU parse of job.data under job.options and
    // returns kOk, or declines without touching them. Implementations must not
    // throw.
    [[nodiscard]] virtual ParseOutcome parse(const ParseJob& job,
                                            std::vector<Token>& tokens) = 0;

    [[nodiscard]] virtual ParseMetrics take_metrics() noexcept = 0;
};

// The reference parse backend: the CPU parser of the codec.
[[nodiscard]] std::unique_ptr<ParseBackend> make_cpu_parse_backend();

// --- Block-level backend ---------------------------------------------------
// A whole DGLZ2 block: entropy decoding plus LZ reconstruction. An accelerator
// can run both stages on its device and write the final block into the
// caller's span; the CPU backend is the reference.

// One block to decode.
struct BlockDecodeJob {
    std::span<const std::byte> payload;
    std::uint32_t expected_size = 0;
    std::uint32_t max_block_size = kMaxBlockSize;
    CodecParams params;            // the TOC codec table entry
    std::uint32_t out_offset = 0;   // first output byte inside the call output
};

struct BlockMetrics {
    std::uint64_t calls = 0;
    std::uint64_t accelerated_blocks = 0;
    std::uint64_t raw_bytes = 0;
    // Kernel-only time of the LZ reconstruction launches (CUDA events).
    std::uint64_t reconstruct_ns = 0;
};

class BlockBackend {
public:
    BlockBackend() = default;
    BlockBackend(const BlockBackend&) = delete;
    BlockBackend& operator=(const BlockBackend&) = delete;
    virtual ~BlockBackend() = default;

    [[nodiscard]] virtual const char* name() const noexcept = 0;

    // Decodes every block into `out` at its out_offset. `statuses` has one
    // entry per block and receives its data status (the CPU statuses).
    // Returns kOk unless the whole call failed (a declined job lets the codec
    // fall back to the CPU). Implementations must not throw.
    [[nodiscard]] virtual BackendError decode(std::span<const BlockDecodeJob> blocks,
                                             std::span<std::byte> out,
                                             std::span<Status> statuses) = 0;

    [[nodiscard]] virtual BlockMetrics take_metrics() noexcept = 0;
};

// The reference block backend: decode_token_streams + reconstruct_into.
[[nodiscard]] std::unique_ptr<BlockBackend> make_cpu_block_backend();

}  // namespace digamma::codec::dglz2
