#pragma once

// Internal: the prefix scanner of one DGLZ/DGLZ2 block payload.
//
// A stream is a concatenation of independent block payloads, so the decoder
// has to find where one payload ends and the next begins before it can hand
// the block to the block decoder. The scanner mirrors the first passes of the
// two decoders (src/codec/dglz/dglz.cpp, src/codec/dglz2/dglz2.cpp): it parses
// the LzHeader, walks the frequency tables and the directory, validates every
// record exactly like the decoder does and sums the comp_size fields to get
// the exact payload length. It never allocates and never reads past the bytes
// it is given.
//
// The returned status is one of:
//   kComplete     one whole block is present; payload_size is its exact length
//   kNeedMore     what is present is a valid prefix; needed_total is the
//                 absolute minimum size (from the start of the payload) that
//                 is required to make progress
//   kInvalid      the prefix cannot become a valid block (bad header, table,
//                 directory record, size, ...)
//   kUnsupported  a feature of a later format version
//
// kNeedMore is not an error in a stream: it just means the caller has to push
// more bytes. Everything else is a fatal payload error.

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>

#include "digamma/codec/detail/byte_io.hpp"
#include "digamma/codec/detail/dglz2/streams.hpp"
#include "digamma/codec/detail/lz/header.hpp"
#include "digamma/codec/detail/lz/streams.hpp"
#include "digamma/codec/dglz/params.hpp"
#include "digamma/codec/dglz2/params.hpp"
#include "digamma/codec/rans/common.hpp"

namespace digamma::codec::detail::stream {

enum class PrefixStatus : std::uint8_t {
    kComplete = 0,
    kNeedMore = 1,
    kInvalid = 2,
    kUnsupported = 3,
};

struct BlockPrefix {
    PrefixStatus status = PrefixStatus::kNeedMore;
    std::uint32_t uncompressed_size = 0;
    std::uint64_t payload_size = 0;  // kComplete: exact length of the block
    std::uint64_t needed_total = 0;  // kNeedMore: absolute minimum required size
};

namespace prefix_detail {

// 256 frequencies of two bytes each.
inline constexpr std::size_t kRansTableBytes = 512;

// Sparse table layout (src/codec/dglz2/tables.hpp): a 32-byte symbol bitmap
// followed by one u16 per present symbol, ascending.
inline constexpr std::size_t kSymbolBitmapBytes = rans::kSymbols / 8;

[[nodiscard]] inline std::size_t popcount(std::uint8_t mask) noexcept {
    return static_cast<std::size_t>(std::popcount(mask));
}

[[nodiscard]] inline BlockPrefix need_more(std::uint64_t total) noexcept {
    BlockPrefix result;
    result.status = PrefixStatus::kNeedMore;
    result.needed_total = total;
    return result;
}

[[nodiscard]] inline BlockPrefix failure(PrefixStatus status) noexcept {
    BlockPrefix result;
    result.status = status;
    return result;
}

[[nodiscard]] inline BlockPrefix complete(std::uint32_t uncompressed_size, std::uint64_t size) noexcept {
    BlockPrefix result;
    result.status = PrefixStatus::kComplete;
    result.uncompressed_size = uncompressed_size;
    result.payload_size = size;
    result.needed_total = size;
    return result;
}

// Sum of one 256-entry frequency table, checked against the rANS scale.
[[nodiscard]] inline bool table_is_valid(std::span<const std::byte> data, std::size_t offset) noexcept {
    std::uint32_t sum = 0;
    for (std::size_t symbol = 0; symbol < rans::kSymbols; ++symbol) {
        sum += load_u16_le(data.data() + offset + 2 * symbol);
    }
    return sum == rans::kScale;
}

// Shared directory pass of both formats: validates every record like the
// decoders' first pass and computes the exact payload length.
//
// `raw_symbol_bound` is the global raw-symbol budget of the block
// (max_raw_symbols of the decoder), `frame_header` the fixed size of a rANS
// frame header (4 + 8 * lanes) and `max_total_raw` the u32 offset limit of the
// decode seam, which both decoders enforce (DGLZ v1 and DGLZ2).
[[nodiscard]] inline BlockPrefix scan_directory(std::span<const std::byte> data, std::size_t cursor,
                                               std::uint8_t stream_mask, std::size_t stream_count,
                                               std::uint32_t num_segments, std::uint32_t expected_size,
                                               std::uint64_t raw_symbol_bound,
                                               std::size_t frame_header,
                                               std::uint64_t max_total_raw) noexcept {
    const std::uint64_t entry_count =
        static_cast<std::uint64_t>(popcount(stream_mask)) * static_cast<std::uint64_t>(num_segments);
    if (entry_count > (data.size() - cursor) / 8) {
        return need_more(static_cast<std::uint64_t>(cursor) + entry_count * 8);
    }

    std::uint64_t raw_budget = 0;
    std::uint64_t total_raw = 0;
    std::uint64_t total_comp = 0;
    for (std::size_t index = 0; index < stream_count; ++index) {
        if ((stream_mask & (1u << index)) == 0) {
            continue;
        }
        std::uint64_t stream_total = 0;
        for (std::uint32_t segment = 0; segment < num_segments; ++segment) {
            const std::uint32_t raw = load_u32_le(data.data() + cursor);
            const std::uint32_t comp = load_u32_le(data.data() + cursor + 4);
            cursor += 8;
            if (raw == 0 && comp != 0) {
                return failure(PrefixStatus::kInvalid);
            }
            if (raw > expected_size) {
                return failure(PrefixStatus::kInvalid);
            }
            stream_total += raw;
            if (stream_total > expected_size) {
                return failure(PrefixStatus::kInvalid);
            }
            raw_budget += raw;
            if (raw_budget > raw_symbol_bound) {
                return failure(PrefixStatus::kInvalid);
            }
            if (raw != 0) {
                if (comp < frame_header) {
                    return failure(PrefixStatus::kInvalid);
                }
                if (raw > max_total_raw - total_raw) {
                    // Mirrors the u32 offset limit of the decode seam (v1).
                    return failure(PrefixStatus::kInvalid);
                }
                total_raw += raw;
                total_comp += comp;
                if (total_comp < comp) {
                    return failure(PrefixStatus::kInvalid);  // overflow, unreachable in practice
                }
            }
        }
        if (stream_total == 0) {
            // A flagged stream must carry at least one symbol.
            return failure(PrefixStatus::kInvalid);
        }
    }

    if (total_comp > std::numeric_limits<std::uint64_t>::max() - static_cast<std::uint64_t>(cursor)) {
        return failure(PrefixStatus::kInvalid);  // u64 overflow, unreachable in practice
    }
    const std::uint64_t payload_size = static_cast<std::uint64_t>(cursor) + total_comp;
    if (data.size() < payload_size) {
        return need_more(payload_size);
    }
    return complete(expected_size, payload_size);
}

}  // namespace prefix_detail

// DGLZ v1 prefix: LzHeader -> frequency tables -> directory -> sum of frames.
// `max_block_size` bounds the uncompressed size recorded in the header.
[[nodiscard]] inline BlockPrefix scan_dglz(std::span<const std::byte> data,
                                          const dglz::CodecParams& params,
                                          std::uint32_t max_block_size) noexcept {
    using namespace prefix_detail;
    if (params.version != dglz::kCodecParamsVersion) {
        return failure(PrefixStatus::kUnsupported);
    }
    if (!params.valid()) {
        return failure(PrefixStatus::kInvalid);
    }
    if (data.size() < lz::kLzHeaderSize) {
        return need_more(lz::kLzHeaderSize);
    }
    const std::optional<lz::LzHeader> parsed = lz::decode_header(data);
    if (!parsed.has_value()) {
        return failure(PrefixStatus::kInvalid);
    }
    const lz::LzHeader header = *parsed;
    if (header.table_per_segment) {
        // DGLZ v1 codes one frequency table per stream, shared by segments.
        return failure(PrefixStatus::kUnsupported);
    }
    const std::uint32_t expected = header.uncompressed_size;
    if (expected == 0 || max_block_size == 0 || expected > max_block_size) {
        return failure(PrefixStatus::kInvalid);
    }

    std::size_t cursor = lz::kLzHeaderSize;
    const std::size_t table_count = popcount(header.stream_mask);
    if (data.size() - cursor < table_count * kRansTableBytes) {
        return need_more(cursor + table_count * kRansTableBytes);
    }
    for (std::size_t index = 0; index < lz::kStreamCount; ++index) {
        if ((header.stream_mask & (1u << index)) == 0) {
            continue;
        }
        if (!table_is_valid(data, cursor)) {
            return failure(PrefixStatus::kInvalid);
        }
        cursor += kRansTableBytes;
    }

    constexpr std::uint64_t kRawSymbolsPerByte = 3;  // see max_raw_symbols in dglz.cpp
    return scan_directory(data, cursor, header.stream_mask, lz::kStreamCount, header.num_segments,
                          expected, kRawSymbolsPerByte * expected,
                          4 + 8 * static_cast<std::size_t>(params.lanes),
                          std::numeric_limits<std::uint32_t>::max());
}

// DGLZ2 prefix: v2 header -> optional LIT bitmap -> tables -> directory.
// `params` must carry lit_ctx_bits: the LIT tables are per context.
[[nodiscard]] inline BlockPrefix scan_dglz2(std::span<const std::byte> data,
                                           const dglz2::CodecParams& params,
                                           std::uint32_t max_block_size) noexcept {
    using namespace prefix_detail;
    if (!dglz2::is_supported_params_version(params.version)) {
        // Version first, like decode_params() and scan_dglz().
        return failure(PrefixStatus::kUnsupported);
    }
    if (!params.valid()) {
        return failure(PrefixStatus::kInvalid);
    }
    if (params.dist_mode != 0) {
        return failure(PrefixStatus::kUnsupported);
    }
    if (data.size() < dglz2::kHeaderSize) {
        return need_more(dglz2::kHeaderSize);
    }
    const std::optional<dglz2::BlockHeader> parsed = dglz2::decode_block_header(data);
    if (!parsed.has_value()) {
        return failure(PrefixStatus::kInvalid);
    }
    const dglz2::BlockHeader header = *parsed;
    const std::uint32_t expected = header.uncompressed_size;
    if (expected == 0 || max_block_size == 0 || expected > max_block_size) {
        return failure(PrefixStatus::kInvalid);
    }
    if ((header.flags & dglz2::kHdrFlagTablePerSegment) != 0) {
        return failure(PrefixStatus::kUnsupported);
    }
    const bool rep = (header.flags & dglz2::kHdrFlagRep) != 0;
    const bool lit_ctx = (header.flags & dglz2::kHdrFlagLitCtx) != 0;
    const bool sparse = (header.flags & dglz2::kHdrFlagSparseTables) != 0;
    if (sparse && (params.flags & dglz2::kFlagSparseTables) == 0) {
        return failure(PrefixStatus::kInvalid);  // the header may not enable what params forbid
    }
    if (rep && (params.flags & dglz2::kFlagRep) == 0) {
        return failure(PrefixStatus::kInvalid);
    }
    if (lit_ctx && (params.flags & dglz2::kFlagLitCtx) == 0) {
        return failure(PrefixStatus::kInvalid);
    }
    if ((header.stream_mask & (1u << dglz2::to_index(dglz2::StreamIndex::kSlot))) != 0) {
        return failure(PrefixStatus::kUnsupported);  // SLOT is reserved for dist_mode != 0
    }
    if ((header.stream_mask & (1u << dglz2::to_index(dglz2::StreamIndex::kRep))) != 0 && !rep) {
        return failure(PrefixStatus::kInvalid);
    }

    std::size_t cursor = dglz2::kHeaderSize;

    // LIT context presence bitmap. It is kept whole (up to 32 bytes for
    // lit_ctx_bits = 8): truncating it to 8 bits loses the tables of the
    // higher contexts and breaks streaming of order-1 blocks.
    const std::size_t context_count = std::size_t{1} << params.lit_ctx_bits;
    std::array<std::uint8_t, 32> presence{};
    std::size_t presence_count = 0;
    if (lit_ctx) {
        const std::size_t bitmap_bytes = (context_count + 7) / 8;
        if (data.size() - cursor < bitmap_bytes) {
            return need_more(cursor + bitmap_bytes);
        }
        for (std::size_t byte = 0; byte < bitmap_bytes; ++byte) {
            presence[byte] = std::to_integer<std::uint8_t>(data[cursor + byte]);
            presence_count += popcount(presence[byte]);
        }
        const std::uint8_t last = presence[bitmap_bytes - 1];
        if (context_count % 8 != 0 && (last >> (context_count % 8)) != 0) {
            return failure(PrefixStatus::kInvalid);  // reserved bits of the bitmap
        }
        cursor += bitmap_bytes;
    }

    // Tables, in stream order: one per present LIT context when lit_ctx is on,
    // one per flagged stream otherwise. Sparse tables are parsed incrementally
    // (bitmap, then the present frequencies) so streaming keeps working.
    for (std::size_t index = 0; index < dglz2::kStreamCount; ++index) {
        if ((header.stream_mask & (1u << index)) == 0) {
            continue;
        }
        std::size_t count = 1;
        if (index == dglz2::to_index(dglz2::StreamIndex::kLit) && lit_ctx) {
            count = presence_count;
        }
        for (std::size_t table = 0; table < count; ++table) {
            if (!sparse) {
                if (data.size() - cursor < kRansTableBytes) {
                    return need_more(cursor + kRansTableBytes);
                }
                if (!table_is_valid(data, cursor)) {
                    return failure(PrefixStatus::kInvalid);
                }
                cursor += kRansTableBytes;
                continue;
            }
            if (data.size() - cursor < kSymbolBitmapBytes) {
                return need_more(cursor + kSymbolBitmapBytes);
            }
            std::size_t present = 0;
            for (std::size_t byte = 0; byte < kSymbolBitmapBytes; ++byte) {
                present += popcount(std::to_integer<std::uint8_t>(data[cursor + byte]));
            }
            if (present == 0) {
                return failure(PrefixStatus::kInvalid);  // K >= 1
            }
            if (data.size() - cursor < kSymbolBitmapBytes + present * 2) {
                return need_more(cursor + kSymbolBitmapBytes + present * 2);
            }
            std::uint32_t sum = 0;
            std::size_t written = 0;
            for (std::size_t symbol = 0; symbol < rans::kSymbols; ++symbol) {
                const std::uint8_t bits =
                    std::to_integer<std::uint8_t>(data[cursor + symbol / 8]);
                if ((bits & (1u << (symbol % 8))) == 0) {
                    continue;
                }
                const std::uint16_t frequency =
                    load_u16_le(data.data() + cursor + kSymbolBitmapBytes + 2 * written);
                if (frequency == 0) {
                    return failure(PrefixStatus::kInvalid);  // present symbol with no weight
                }
                sum += frequency;
                ++written;
            }
            if (sum != rans::kScale) {
                return failure(PrefixStatus::kInvalid);
            }
            cursor += kSymbolBitmapBytes + present * 2;
        }
    }

    constexpr std::uint64_t kRawSymbolsPerByte = 4;  // see max_raw_symbols in dglz2.cpp
    return scan_directory(data, cursor, header.stream_mask, dglz2::kStreamCount, header.num_segments,
                          expected, kRawSymbolsPerByte * expected,
                          4 + 8 * static_cast<std::size_t>(params.lanes),
                          std::numeric_limits<std::uint32_t>::max());
}

}  // namespace digamma::codec::detail::stream
