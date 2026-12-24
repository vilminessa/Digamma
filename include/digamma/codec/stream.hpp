#pragma once

// Streaming API of the block codecs (R6) and the batch decoder (R7).
//
// A stream is the concatenation of ordinary, independent block payloads of one
// codec (DGLZ v1 or DGLZ2). Nothing is added between the blocks and the wire
// format of a block does not change: every DGLZ/DGLZ2 payload is
// self-delimiting (LzHeader, frequency tables, directory, rANS frames), so the
// decoder finds the block boundaries itself. STORE (0x00) has no
// self-delimiting payload; a STORE block is fed explicitly with
// DecompressStream::push_block().
//
// Resource use is bounded by one block, not by the stream length:
// CompressStream holds at most block_size bytes of input plus one encoded
// payload, DecompressStream holds at most one payload and decodes it straight
// into the caller's buffer.
//
// Every entry point is noexcept and reports through codec::Status. Fatal
// errors are sticky: once one is returned, every later call returns it too.
// Two refusals are deliberately NOT fatal and leave the stream untouched:
//   - next() with a too-small output buffer: kInvalid, written = the required
//     size, retry with a larger buffer;
//   - push() on a STORE stream (use push_block), and finish()/push_block()
//     while a block is pending (drain it with next() first): the stream can
//     still make progress afterwards.
//
// One instance drives one stream; instances share no state and can be used
// independently (not concurrently on the same instance).

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/dglz/dglz.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"
#include "digamma/codec/status.hpp"

namespace digamma::codec {

inline constexpr std::uint64_t kNoLimit = ~std::uint64_t{0};
inline constexpr std::uint32_t kDefaultStreamBlockSize = 4u << 20;  // 4 MiB

// Resource limits of one stream. `kNoLimit` disables a limit.
//
//   max_block_size    largest uncompressed size of one block (also bounds the
//                     block size of a CompressStream)
//   max_total_in      total bytes accepted by push()/push_block()
//   max_total_out     total bytes produced (decoded or compressed)
//   max_block_payload largest encoded payload of one block
//   max_decode_memory peak memory of decoding one block (see below)
//   expected_total_out if set, finish() requires exactly this many output bytes
struct StreamLimits {
    // u32 like the block header's size field: kNoLimit does not fit here, use
    // 0xFFFFFFFF for the largest block the format can describe.
    std::uint32_t max_block_size = 16u << 20;  // 16 MiB: a safe default, raise it if needed
    std::uint64_t max_total_in = kNoLimit;
    std::uint64_t max_total_out = kNoLimit;
    std::uint64_t max_block_payload = kNoLimit;
    // Estimated peak heap of decoding one block: token streams + entropy
    // arena + output block. Checked before those buffers are allocated, so a
    // tiny payload that declares huge streams is refused up front. kNoLimit
    // (default) applies the process-wide default of set_decode_memory_limit()
    // - 0 unless the `dgm` CLI was given --max-decode-memory; 0 disables the
    // check; any other value is the cap in bytes. Only the DGLZ2 decoder can
    // estimate its peak; the other codecs ignore this field.
    std::uint64_t max_decode_memory = kNoLimit;
    std::uint64_t expected_total_out = kNoLimit;
};

// Process-wide decode memory cap in bytes, applied when a StreamLimits
// leaves max_decode_memory at kNoLimit. It exists so the `dgm` CLI can apply
// --max-decode-memory to the archive decoder without threading the option
// through every layer; 0 (the default) means no cap. Thread-safe: decode
// workers read it once per block. Embedders should set
// StreamLimits::max_decode_memory instead.
void set_decode_memory_limit(std::uint64_t bytes) noexcept;
[[nodiscard]] std::uint64_t decode_memory_limit() noexcept;

// One encoded block produced by CompressStream. `payload` points into the
// stream's internal buffer and stays valid until the next call that produces a
// block (push/flush/finish) or until the stream is destroyed.
struct StreamBlock {
    std::span<const std::byte> payload{};
    std::uint32_t uncompressed_size = 0;
};

// Splits the input into blocks of at most block_size bytes and encodes each
// with the block codec. The output is deterministic: it depends only on the
// input bytes and the configuration, not on how the input is split into push()
// calls.
//
// The constructors do not allocate; a bad configuration is reported by the
// first call. The v1 constructors use dglz::Config (DGLZ), the v2 one
// dglz2::Config (DGLZ2).
class CompressStream {
public:
    explicit CompressStream(std::uint32_t block_size = kDefaultStreamBlockSize,
                            StreamLimits limits = {}) noexcept;
    explicit CompressStream(const dglz::Config& config,
                            std::uint32_t block_size = kDefaultStreamBlockSize,
                            StreamLimits limits = {}) noexcept;
    explicit CompressStream(const dglz2::Config& config,
                            std::uint32_t block_size = kDefaultStreamBlockSize,
                            StreamLimits limits = {}) noexcept;

    CompressStream(const CompressStream&) = delete;
    CompressStream& operator=(const CompressStream&) = delete;
    // After a move the source is reset to an empty stream with the same
    // configuration and status (next() returns false, totals are zero); while
    // the status is kOk it can be reused.
    CompressStream(CompressStream&&) noexcept;
    CompressStream& operator=(CompressStream&&) noexcept;

    [[nodiscard]] std::uint8_t codec_id() const noexcept { return codec_id_; }
    [[nodiscard]] Status status() const noexcept { return status_; }
    [[nodiscard]] std::uint64_t total_in() const noexcept { return total_in_; }
    [[nodiscard]] std::uint64_t total_out() const noexcept { return total_out_; }
    [[nodiscard]] std::uint32_t block_size() const noexcept { return block_size_; }

    // Accepts input. `consumed` is the number of bytes taken from `data`; the
    // rest belongs to the next call. Whether a block is ready is reported by
    // next(), not by `consumed`: a push that exactly fills a block returns kOk
    // with consumed == data.size() and a pending block, while an empty push
    // returns kOk with consumed == 0 and nothing pending.
    [[nodiscard]] Status push(std::span<const std::byte> data, std::size_t& consumed) noexcept;

    // Encodes the current partial block (if any). kInvalid while a block is
    // still pending: drain it first.
    [[nodiscard]] Status flush() noexcept;

    // flush() plus "no more input": later push()/flush() calls are rejected.
    [[nodiscard]] Status finish() noexcept;

    // Hands out the pending encoded block. Returns false when none is ready.
    bool next(StreamBlock& block) noexcept;

private:
    [[nodiscard]] Status fail(Status status) noexcept;
    [[nodiscard]] Status encode_pending() noexcept;
    void reset_state() noexcept;

    std::uint8_t codec_id_ = dglz::kCodecDglz;
    StreamLimits limits_{};
    dglz::Config v1_config_{};
    dglz2::Config v2_config_{};
    Status status_ = Status::kOk;
    std::uint32_t block_size_ = kDefaultStreamBlockSize;
    std::vector<std::byte> in_;   // uncompressed bytes of the current block
    std::vector<std::byte> out_;  // encoded payload of the pending block
    std::uint32_t pending_uncompressed_ = 0;
    bool have_pending_ = false;
    bool finished_ = false;
    std::uint64_t total_in_ = 0;
    std::uint64_t total_out_ = 0;
};

// Decodes a stream of independent block payloads of one codec. The block
// boundaries come from the payload prefix (see the internal prefix scanner);
// the block itself is decoded by the block codec with the parameters given at
// construction.
//
// The constructors do not allocate. `params` is the 24-byte codec parameter
// block of the TOC codec table (its layout is documented in
// digamma/codec/dglz/params.hpp and digamma/codec/dglz2/params.hpp);
// DecompressStream(uint8_t, params) parses it, the typed overloads take it
// already parsed.
class DecompressStream {
public:
    explicit DecompressStream(std::uint8_t codec_id, std::span<const std::byte> params,
                              StreamLimits limits = {}) noexcept;
    explicit DecompressStream(const dglz::CodecParams& params, StreamLimits limits = {}) noexcept;
    explicit DecompressStream(const dglz2::CodecParams& params, StreamLimits limits = {}) noexcept;

    DecompressStream(const DecompressStream&) = delete;
    DecompressStream& operator=(const DecompressStream&) = delete;
    // After a move the source is reset to an empty stream with the same
    // codec, parameters and status (pending_size() is 0, has_pending() is
    // false); while the status is kOk it can be reused.
    DecompressStream(DecompressStream&&) noexcept;
    DecompressStream& operator=(DecompressStream&&) noexcept;

    [[nodiscard]] std::uint8_t codec_id() const noexcept { return codec_id_; }
    [[nodiscard]] Status status() const noexcept { return status_; }
    [[nodiscard]] std::uint64_t total_in() const noexcept { return total_in_; }
    [[nodiscard]] std::uint64_t total_out() const noexcept { return total_out_; }

    // Feeds stream bytes. `consumed` is the number of bytes taken from `data`.
    // Whether a decoded block is ready is reported by has_pending()/next(),
    // not by `consumed`: a push can take everything and still leave a block
    // pending, and an empty span is legal (kOk, consumed == 0; it drains
    // nothing and never loops). Not supported for a STORE stream (use
    // push_block).
    [[nodiscard]] Status push(std::span<const std::byte> data, std::size_t& consumed) noexcept;

    // Feeds one already-delimited block: the payload is `payload` and it
    // expands to `uncompressed_size` bytes. Required for STORE (which has no
    // self-delimiting payload), also accepted for DGLZ/DGLZ2 (the payload is
    // then validated exactly like an inline block). kInvalid while another
    // block is pending.
    [[nodiscard]] Status push_block(std::span<const std::byte> payload,
                                    std::uint32_t uncompressed_size) noexcept;

    // Uncompressed size of the pending block, 0 when none is pending (or the
    // pending STORE block is empty: next() with an empty buffer consumes it).
    [[nodiscard]] std::uint32_t pending_size() const noexcept {
        return have_pending_ ? pending_size_ : 0;
    }

    // True while a block is waiting for next(). Distinguishes "no block" from
    // an empty STORE block, which pending_size() reports as 0 too.
    [[nodiscard]] bool has_pending() const noexcept { return have_pending_; }

    // Decodes the pending block into `out`.
    //
    //   out.size() < pending_size(): kInvalid, written = pending_size()
    //                                (retry with a larger buffer)
    //   nothing pending:             kOk, written = 0
    //   otherwise:                   kOk, written = pending_size()
    //
    // A decode error is fatal (sticky). A too-small buffer is not: the stream
    // is left untouched.
    [[nodiscard]] Status next(std::span<std::byte> out, std::size_t& written) noexcept;

    // Verifies that the stream ended on a block boundary and that
    // expected_total_out (if set) was reached. A partial trailing block is
    // kTruncated; a pending block must be drained first (kInvalid).
    [[nodiscard]] Status finish() noexcept;

private:
    [[nodiscard]] Status fail(Status status) noexcept;
    [[nodiscard]] Status scan_prefix() noexcept;
    [[nodiscard]] Status begin_pending(std::uint32_t uncompressed_size) noexcept;
    [[nodiscard]] dglz::Config v1_config() const noexcept;
    void reset_state() noexcept;

    std::uint8_t codec_id_ = dglz::kCodecStore;
    StreamLimits limits_{};
    dglz::CodecParams v1_params_{};
    dglz2::CodecParams v2_params_{};
    Status status_ = Status::kOk;
    std::vector<std::byte> in_;  // payload of the current (possibly partial) block
    std::uint64_t needed_total_ = 0;  // minimum size the prefix scanner asked for
    std::uint32_t pending_size_ = 0;
    bool have_pending_ = false;
    bool finished_ = false;
    std::uint64_t total_in_ = 0;
    std::uint64_t total_out_ = 0;
};

// --- Batch decoding (R7) ----------------------------------------------------

namespace dglz2 {

// Reusable decode scratch of the DGLZ2 decoder. It is an internal type: the
// definition lives in src/codec/dglz2/workspace.hpp, not in the public API.
struct DecodeWorkspace;

}  // namespace dglz2

// One block of a batch. `params` is the 24-byte parameter block of the codec
// (empty means the codec defaults; it must be empty for STORE, like
// DecompressStream(kCodecStore, params)); `expected_size` is the exact
// uncompressed size, required for every codec (STORE included).
//
// The 24-byte block is the TOC codec table entry, little-endian:
//   0  u8   version (1 DGLZ; 2 or 3 DGLZ2)
//   1  u8   lanes
//   2  u8   rans_scale_bits
//   3  u8   flags (LZ / REP / LIT_CTX / SPARSE_TABLES, format specific)
//   4  u8   segment_shift
//   5  u8   min_match
//   6  ...  format specific (v2/v3: lit_ctx_bits, rep_count)
//   8  u32  substream_size
//   12 u32  max_match
//   16 u32  window
//   20 ...  format specific (v2: parse_mode, dist_mode, reserved)
// See digamma/codec/dglz/params.hpp, digamma/codec/dglz2/params.hpp and
// docs/DGLZ.md / docs/DGLZ2.md for the exact per-version layout.
struct BatchBlock {
    std::uint8_t codec_id = dglz::kCodecStore;
    std::span<const std::byte> params;
    std::span<const std::byte> payload;
    std::uint32_t expected_size = 0;
};

// Per-block outcome: `written` is the number of bytes written on success (or
// the required size when the output buffer was too small).
struct BatchItemResult {
    Status status = Status::kInvalid;
    std::size_t written = 0;
};

// Decodes many blocks in one call. Each block is decoded straight into its
// output span; a failure of one block never stops the others (every entry of
// `results` is filled, the returned status is the first non-kOk one).
//
// Limits: only the per-block limits of StreamLimits are applied -
// max_block_size (expected size), max_block_payload (compressed payload of
// one block, for STORE the payload itself) and max_decode_memory (estimated
// decode peak, DGLZ2 only, same semantics as in DecompressStream).
// max_total_in, max_total_out and
// expected_total_out describe one byte stream and are ignored here: a batch
// has no stream order or byte accounting to hang them on, so callers that need
// aggregate limits check the payload/expected sizes themselves.
//
// The decoder keeps no per-block heap state: one workspace serves the whole
// call (the plain overload owns a local one, the workspace overload uses the
// caller's), so the codec scratch is rebuilt once instead of once per block.
// The public codec entry points do not accept an external workspace yet, so
// the DGLZ v1 and STORE blocks still allocate inside their own call.
class BatchDecoder {
public:
    explicit BatchDecoder(StreamLimits limits = {}) noexcept;

    BatchDecoder(const BatchDecoder&) = delete;
    BatchDecoder& operator=(const BatchDecoder&) = delete;
    BatchDecoder(BatchDecoder&&) noexcept = default;
    BatchDecoder& operator=(BatchDecoder&&) noexcept = default;

    // `outputs[i]` must hold at least blocks[i].expected_size bytes and
    // `results` must have one entry per block. Mixed codecs and parameters are
    // allowed. Returns the first non-kOk item status (kOk if all succeeded).
    [[nodiscard]] Status decode(std::span<const BatchBlock> blocks,
                                std::span<std::span<std::byte>> outputs,
                                std::span<BatchItemResult> results) noexcept;

    // Workspace-aware variant: the DGLZ2 blocks reuse the workspace buffers
    // (src/codec/dglz2/workspace.hpp) instead of allocating them per block.
    // DGLZ v1 and STORE decode as above; results and the return value are the
    // same as the overload without a workspace.
    [[nodiscard]] Status decode(std::span<const BatchBlock> blocks,
                                std::span<std::span<std::byte>> outputs,
                                std::span<BatchItemResult> results,
                                dglz2::DecodeWorkspace& workspace) noexcept;

private:
    [[nodiscard]] BatchItemResult decode_one(const BatchBlock& block, std::span<std::byte> out,
                                             dglz2::DecodeWorkspace* workspace) noexcept;
    [[nodiscard]] Status decode_blocks(std::span<const BatchBlock> blocks,
                                       std::span<std::span<std::byte>> outputs,
                                       std::span<BatchItemResult> results,
                                       dglz2::DecodeWorkspace* workspace) noexcept;

    StreamLimits limits_{};
};

// Convenience wrapper: a fresh BatchDecoder per call.
[[nodiscard]] Status decode_batch(std::span<const BatchBlock> blocks,
                                  std::span<std::span<std::byte>> outputs,
                                  std::span<BatchItemResult> results,
                                  StreamLimits limits = {}) noexcept;

}  // namespace digamma::codec
