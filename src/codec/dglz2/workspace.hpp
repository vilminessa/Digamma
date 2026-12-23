#pragma once

// Internal: reusable decode scratch of the DGLZ2 decoder.
//
// One DecodeWorkspace keeps every heap buffer that the CPU decode path would
// otherwise rebuild for every block (the frequency LUTs, the directory, the
// frame job lists, the entropy arena and the token streams). Decoding many
// blocks with the same workspace reuses the allocations instead of paying them
// per block; the buffers only grow, never shrink. It is move-only and drives
// one decode at a time.
//
// Not part of the public API: the workspace-aware entry point is the overload
// of BatchDecoder::decode in digamma/codec/stream.hpp. The type is defined here
// (source-local) because its members are codec internals.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/detail/dglz2/token_block.hpp"
#include "digamma/codec/dglz2/backend.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"
#include "rans_ctx.hpp"

namespace digamma::codec::dglz2 {

// One directory record per (stream, segment).
struct SegmentEntry {
    std::uint32_t raw_size = 0;
    std::uint32_t comp_size = 0;
};

// One decoded frame waiting to be scattered into its stream.
struct PendingFrame {
    std::size_t stream = 0;
    std::uint32_t segment = 0;
    std::uint32_t raw_size = 0;
    std::uint32_t out_offset = 0;
};

struct DecodeWorkspace {
    DecodeWorkspace() noexcept = default;
    DecodeWorkspace(const DecodeWorkspace&) = delete;
    DecodeWorkspace& operator=(const DecodeWorkspace&) = delete;
    DecodeWorkspace(DecodeWorkspace&&) noexcept = default;
    DecodeWorkspace& operator=(DecodeWorkspace&&) noexcept = default;

    // The block being decoded; its token streams keep their capacity.
    TokenBlock block;
    std::vector<SegmentEntry> directory;
    std::vector<DecodeFrameJob> frame_jobs;
    std::vector<PendingFrame> pending;
    std::vector<std::byte> token_buffer;
    // Frequency tables of the LIT contexts and the decoder LUTs of all
    // streams (rebuilt per block into the same buffers).
    LitModel lit_model;
    std::array<rans::DecodeTable, kStreamCount> luts{};
};

// Noexcept decode into `out` that reuses the buffers of `workspace`. Same
// statuses as the overload without a workspace; `out` must have exactly the
// expected block size.
[[nodiscard]] Status decompress_into(std::span<const std::byte> payload, std::span<std::byte> out,
                                     const CodecParams& params, std::uint32_t max_block_size,
                                     DecodeWorkspace& workspace) noexcept;

// Same, with an explicit peak-memory cap for one block: before the token
// streams and the entropy arena are allocated, the decoder checks
// 2 * (sum of the directory raw sizes) + expected size against
// `max_memory_bytes` and fails with kInvalid when it does not fit. 0 disables
// the check. `workspace` may be null (a local workspace is used).
[[nodiscard]] Status decompress_into_limited(std::span<const std::byte> payload,
                                             std::span<std::byte> out, const CodecParams& params,
                                             std::uint32_t max_block_size,
                                             std::uint64_t max_memory_bytes,
                                             DecodeWorkspace* workspace = nullptr) noexcept;

// Process-wide default decode memory cap (0 = none) used when a decode call
// carries no explicit cap. Set through the public set_decode_memory_limit()
// of digamma/codec/stream.hpp. Inline so the probe TU of ratio_test.cpp, which
// includes dglz2.cpp a second time, does not duplicate the symbol.
inline std::atomic<std::uint64_t>& process_decode_memory_limit_storage() noexcept {
    static std::atomic<std::uint64_t> limit{0};
    return limit;
}

inline void set_process_decode_memory_limit(std::uint64_t bytes) noexcept {
    process_decode_memory_limit_storage().store(bytes, std::memory_order_relaxed);
}

inline std::uint64_t process_decode_memory_limit() noexcept {
    return process_decode_memory_limit_storage().load(std::memory_order_relaxed);
}

}  // namespace digamma::codec::dglz2
