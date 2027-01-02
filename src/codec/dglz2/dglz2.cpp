#include "digamma/codec/dglz2/dglz2.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "digamma/codec/detail/byte_io.hpp"
#include "digamma/codec/dglz2/backend.hpp"
#include "digamma/codec/detail/dglz2/encode_options.hpp"
#include "digamma/codec/detail/dglz2/match_finder.hpp"
#include "digamma/codec/detail/dglz2/parser.hpp"
#include "digamma/codec/detail/dglz2/streams.hpp"
#include "digamma/codec/detail/dglz2/token_block.hpp"
#include "digamma/codec/detail/lz/copy_match.hpp"
#include "digamma/codec/detail/lz/varint.hpp"
#include "digamma/codec/detail/rans/encode_model.hpp"
#include "digamma/codec/detail/rans/model.hpp"
#include "digamma/codec/detail/rans/serialize.hpp"
#include "digamma/codec/rans/codec.hpp"
#include "compress_internal.hpp"
#include "rans_ctx.hpp"
#include "tables.hpp"
#include "workspace.hpp"

namespace digamma::codec::dglz2 {
namespace {

using rans::DecodeTable;
using rans::EncoderOutput;
using rans::FrameView;
using rans::FrequencyTable;

constexpr std::size_t kStreamCount = dglz2::kStreamCount;

// 256 frequencies of two bytes each.
constexpr std::size_t kTableBytes = rans::kSymbols * 2;

[[nodiscard]] std::uint8_t stream_bit(std::size_t index) noexcept {
    return static_cast<std::uint8_t>(1u << index);
}

[[nodiscard]] std::size_t popcount(std::uint8_t mask) noexcept {
    return static_cast<std::size_t>(std::popcount(mask));
}

// Global bound on the raw symbols of all eight streams for a block of `size`
// bytes: LIT <= size, LL <= matches + 1, ML = D0 = D1 = D2 = matches and
// REP <= matches, with matches <= size/3 (a match covers at least 3 bytes),
// so the total is at most size + 6*(size/3) + 1 = 3*size + 1 <= 4*size.
[[nodiscard]] constexpr std::uint64_t max_raw_symbols(std::uint32_t size) noexcept {
    return 4ull * size;
}

[[nodiscard]] std::uint8_t byte_value(std::byte value) noexcept {
    return std::to_integer<std::uint8_t>(value);
}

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

// One CPU reference backend per thread, reused across blocks: its LUTs and
// scratch buffers keep their capacity instead of being rebuilt for every
// block. The backend resets its per-call state itself.
[[nodiscard]] Backend& cpu_entropy_backend() {
    static thread_local const std::unique_ptr<Backend> backend = make_cpu_entropy_backend();
    return *backend;
}

// Runs the optional accelerated backend for one decode job; a backend that
// declines or fails is replaced by the CPU reference, which is also the
// default. Data errors are never retried on the CPU.
[[nodiscard]] DecodeOutcome decode_with_backend(Backend* backend, const DecodeJob& job,
                                                std::span<std::byte> out) {
    if (backend != nullptr) {
        DecodeOutcome outcome;
        try {
            outcome = backend->decode(job, out);
        } catch (...) {
            // The seam contract says decode() must not throw; a broken
            // implementation is a backend failure, never an escaping exception.
            outcome = DecodeOutcome{BackendError::kDeviceError, Status::kOk};
        }
        if (outcome.error == BackendError::kOk) {
            return outcome;
        }
    }
    const DecodeOutcome outcome = cpu_entropy_backend().decode(job, out);
    if (outcome.error != BackendError::kOk) {
        return DecodeOutcome{BackendError::kOk, Status::kInvalid};
    }
    return outcome;
}

// Encode counterpart of decode_with_backend().
[[nodiscard]] EncodeOutcome encode_with_backend(Backend* backend, const EncodeJob& job,
                                                std::span<std::byte> payload_out) {
    if (backend != nullptr) {
        EncodeOutcome outcome;
        try {
            outcome = backend->encode(job, payload_out);
        } catch (...) {
            outcome = EncodeOutcome{BackendError::kDeviceError, Status::kOk};
        }
        if (outcome.error == BackendError::kOk) {
            return outcome;
        }
    }
    const EncodeOutcome outcome = cpu_entropy_backend().encode(job, payload_out);
    if (outcome.error != BackendError::kOk) {
        return EncodeOutcome{BackendError::kOk, Status::kInvalid};
    }
    return outcome;
}

void append_distance(TokenStreams& streams, StreamIndex index, std::uint32_t segment,
                     std::uint8_t value) {
    streams.stream(index).push_back(static_cast<std::byte>(value));
    streams.segments(index)[segment] += 1;
}

[[nodiscard]] std::uint8_t stream_mask_of(const TokenStreams& streams) noexcept {
    std::uint8_t mask = 0;
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if (!streams.data[index].empty()) {
            mask = static_cast<std::uint8_t>(mask | stream_bit(index));
        }
    }
    return mask;
}

[[nodiscard]] Status build_table(std::span<const std::byte> stream, FrequencyTable& table) noexcept {
    std::array<std::uint64_t, rans::kSymbols> histogram{};
    for (const std::byte value : stream) {
        ++histogram[std::to_integer<std::size_t>(value)];
    }
    if (rans::normalize(histogram, static_cast<std::uint64_t>(stream.size()), rans::kScale,
                        table.freq) != rans::Status::kOk) {
        return Status::kInvalid;
    }
    rans::build_cum(table.freq, table.cum);
    return Status::kOk;
}

// Visits every literal with its context: the high ctx_bits bits of the
// previous literal, and the chain restarts (previous = 0) at every segment.
// Shared by the presence scan, the model builder and the entropy backend
// (detail::for_each_lit_context in lit_tables.hpp) so they agree exactly.

// Contexts that hold at least one literal, as the 32-byte presence bitmap.
// Returns the number of present contexts.
[[nodiscard]] std::size_t lit_presence(std::span<const std::byte> literals,
                                      std::span<const std::uint32_t> segment_sizes,
                                      std::uint8_t ctx_bits,
                                      std::array<std::uint8_t, detail::kLitPresenceBytes>& presence) noexcept {
    presence.fill(0);
    std::array<std::uint64_t, kMaxContexts> totals{};
    detail::for_each_lit_context(literals, segment_sizes, ctx_bits,
                                 [&totals](std::uint8_t context, std::uint8_t) { ++totals[context]; });
    std::size_t count = 0;
    const std::size_t context_count = std::size_t{1} << ctx_bits;
    for (std::size_t context = 0; context < context_count; ++context) {
        if (totals[context] != 0) {
            presence[context / 8] = static_cast<std::uint8_t>(presence[context / 8] | (1u << (context % 8)));
            ++count;
        }
    }
    return count;
}

// Builds the per-context LIT models. Each segment restarts the context chain
// (prev_literal = 0), exactly like the decoder. The histograms live on the heap:
// 256 contexts of 256 counters would overflow the Windows stack.
[[nodiscard]] Status build_lit_model(const TokenStreams& streams, std::uint8_t ctx_bits,
                                     bool sparse_tables, LitModel& out) {
    out = LitModel{};
    out.ctx_bits = ctx_bits;
    const std::size_t context_count = std::size_t{1} << ctx_bits;
    std::vector<std::array<std::uint64_t, rans::kSymbols>> histogram(context_count);
    std::vector<std::uint64_t> totals(context_count, 0);

    detail::for_each_lit_context(streams.view(StreamIndex::kLit), streams.segments(StreamIndex::kLit), ctx_bits,
                                 [&histogram, &totals](std::uint8_t context, std::uint8_t value) {
                                     ++histogram[context][value];
                                     ++totals[context];
                                 });

    // Deterministic table selection (all contexts for ctx_bits <= 3, a
    // benefit-based subset for order-1).
    detail::lit_select_contexts(histogram, totals, ctx_bits, sparse_tables, out.presence);
    out.tables.resize(context_count);
    for (std::size_t context = 0; context < context_count; ++context) {
        if (!out.has_table(context)) {
            continue;
        }
        if (rans::normalize(histogram[context], totals[context], rans::kScale,
                            out.tables[context].freq) != rans::Status::kOk) {
            return Status::kInvalid;
        }
        rans::build_cum(out.tables[context].freq, out.tables[context].cum);
    }
    return Status::kOk;
}

// Feature combination actually used for one packed block.
struct Features {
    bool rep = false;
    bool lit_ctx = false;

    [[nodiscard]] bool operator==(const Features&) const = default;
};

// What the token streams look like, before any feature decision.
struct BlockStats {
    std::uint32_t size = 0;
    std::uint64_t literals = 0;   // literal bytes
    std::uint64_t match_bytes = 0;  // bytes covered by matches
    std::uint32_t matches = 0;
    std::uint32_t rep_matches = 0;
    std::uint32_t short_matches = 0;  // matches shorter than kMinMatchEnc (repeat-only)
};

[[nodiscard]] BlockStats stats_of(const std::vector<Token>& tokens, std::uint32_t size) noexcept {
    BlockStats stats;
    stats.size = size;
    for (const Token& token : tokens) {
        if (token.kind == Token::Kind::kLiteralRun) {
            stats.literals += token.length;
        } else {
            ++stats.matches;
            stats.match_bytes += token.length;
            if (token.rep_index >= 0) {
                ++stats.rep_matches;
            }
            if (token.length < lz::kMinMatchEnc) {
                ++stats.short_matches;
            }
        }
    }
    return stats;
}

// Clears `streams` for a new token list and reserves what that list can need:
// every byte is a literal or part of a match, so LIT is exactly
// size - match_bytes, and each match contributes at most one value to
// LL/ML/D*/REP. The nine vectors keep their capacity across calls.
void reset_streams(TokenStreams& streams, std::uint32_t segments, const BlockStats& stats) {
    for (std::vector<std::byte>& stream : streams.data) {
        stream.clear();
    }
    for (std::vector<std::uint32_t>& sizes : streams.segment_sizes) {
        sizes.assign(segments, 0);
    }
    const std::size_t literal_bytes = static_cast<std::size_t>(stats.size - stats.match_bytes);
    streams.stream(StreamIndex::kLit).reserve(literal_bytes);
    streams.stream(StreamIndex::kLl).reserve(stats.matches + 1);
    for (const StreamIndex index :
         {StreamIndex::kMl, StreamIndex::kD0, StreamIndex::kD1, StreamIndex::kD2, StreamIndex::kRep}) {
        streams.stream(index).reserve(stats.matches);
    }
}

// Distributes the tokens over the eight streams. With `rep` false every match
// writes its distance bytes, whatever the parser recorded.
[[nodiscard]] Status build_streams(const std::vector<Token>& tokens, std::span<const std::byte> data,
                                   const Config& config, bool rep, TokenStreams& streams,
                                   const BlockStats& stats) {
    const std::uint32_t segments =
        num_segments(static_cast<std::uint32_t>(data.size()), config.segment_shift);
    reset_streams(streams, segments, stats);
    for (const Token& token : tokens) {
        // Defensive: the callers validate backend tokens, the CPU parser is
        // trusted, but an out-of-block token must never index a stream.
        if (token.position >= data.size()) {
            return Status::kInvalid;
        }
        const std::uint32_t segment = segment_of(token.position, config.segment_shift);
        if (segment >= segments) {
            return Status::kInvalid;
        }
        if (token.kind == Token::Kind::kLiteralRun) {
            std::vector<std::byte>& literals = streams.stream(StreamIndex::kLit);
            for (std::uint32_t offset = 0; offset < token.length; ++offset) {
                literals.push_back(data[token.position + offset]);
            }
            streams.segments(StreamIndex::kLit)[segment] += token.length;
            lz::append_lz_value(streams.stream(StreamIndex::kLl), token.length);
            streams.segments(StreamIndex::kLl)[segment] +=
                static_cast<std::uint32_t>(lz::lz_value_size(token.length));
        } else {
            const std::uint32_t matchlen_code = token.length - lz::kMinMatch;
            lz::append_lz_value(streams.stream(StreamIndex::kMl), matchlen_code);
            streams.segments(StreamIndex::kMl)[segment] +=
                static_cast<std::uint32_t>(lz::lz_value_size(matchlen_code));
            if (rep) {
                streams.stream(StreamIndex::kRep).push_back(
                    static_cast<std::byte>(token.rep_index >= 0 ? token.rep_index : 4));
                streams.segments(StreamIndex::kRep)[segment] += 1;
            }
            if (!rep || token.rep_index < 0) {
                const std::uint32_t dcode = token.distance - 1;
                append_distance(streams, StreamIndex::kD0, segment, static_cast<std::uint8_t>(dcode & 0xFFu));
                append_distance(streams, StreamIndex::kD1, segment,
                                static_cast<std::uint8_t>((dcode >> 8) & 0xFFu));
                append_distance(streams, StreamIndex::kD2, segment,
                                static_cast<std::uint8_t>((dcode >> 16) & 0xFFu));
            }
        }
    }
    return Status::kOk;
}

// Only the LIT stream and its per-segment sizes: the context heuristic needs
// the literal order and the segment bounds, not the other seven streams.
[[nodiscard]] bool collect_lit(const std::vector<Token>& tokens, std::span<const std::byte> data,
                               std::uint8_t segment_shift, std::uint32_t segments,
                               std::uint64_t literal_bytes, std::vector<std::byte>& literals,
                               std::vector<std::uint32_t>& segment_sizes) {
    literals.clear();
    literals.reserve(static_cast<std::size_t>(literal_bytes));
    segment_sizes.assign(segments, 0);
    for (const Token& token : tokens) {
        if (token.kind != Token::Kind::kLiteralRun) {
            continue;
        }
        if (token.position >= data.size()) {
            return false;
        }
        const std::uint32_t segment = segment_of(token.position, segment_shift);
        if (segment >= segments) {
            return false;
        }
        for (std::uint32_t offset = 0; offset < token.length; ++offset) {
            literals.push_back(data[token.position + offset]);
        }
        segment_sizes[segment] += token.length;
    }
    return true;
}

// A repeated match may be as short as kMinMatch (3). If REP is not used in the
// packed block such a token gets no REP code, and a new-distance match of
// length 3 is not representable (docs/DGLZ2.md §5.1). Merges those bytes into
// the surrounding literal runs. Every kept match keeps exactly one preceding
// literal run (possibly empty), because the decoder expects one LL value per
// match.
//
// Writes into `out` (reused across calls) and returns true when anything was
// expanded, so the caller can skip the pass when no short match exists.
[[nodiscard]] bool expand_short_matches(const std::vector<Token>& tokens, std::vector<Token>& out) {
    out.clear();
    out.reserve(tokens.size());
    bool changed = false;
    std::uint32_t literal_start = 0;
    std::uint32_t literal_end = 0;
    for (const Token& token : tokens) {
        if (token.kind == Token::Kind::kLiteralRun || token.length < lz::kMinMatchEnc) {
            changed = changed || token.kind == Token::Kind::kMatch;
            literal_end = std::max(literal_end, token.position + token.length);
            continue;
        }
        out.push_back(Token::literal(literal_start, literal_end - literal_start));
        out.push_back(token);
        literal_start = token.position + token.length;
        literal_end = literal_start;
    }
    if (literal_end > literal_start) {
        out.push_back(Token::literal(literal_start, literal_end - literal_start));
    }
    return changed;
}

// Heuristic for blocks above kAutoTrialLimit, used when the entropy estimate
// below is not decisive.
//
// REP pays when it replaces the three D streams by one REP stream. That needs
// either enough repeated distances to amortise the extra table and frames, or
// a match set that is entirely repeated (then D0/D1/D2 disappear completely).
// Measured on the corpus set: json_1m has 54 rep matches out of 81 and loses
// with REP, prose_1m has 5750 out of 6865 and wins by 14%, a_1m has a single
// all-rep match and wins by 33%.
//
// LIT contexts need a literal stream large enough to amortise 512 bytes per
// context, and few enough contexts that each table stays well trained.
inline constexpr std::uint32_t kRepAmortiseMatches = 256;

[[nodiscard]] Features choose_features(const BlockStats& stats, std::size_t contexts,
                                       const Config& config) noexcept {
    Features features;
    const bool rep_worthwhile =
        stats.matches > 0 &&
        ((stats.rep_matches >= kRepAmortiseMatches && 2ull * stats.rep_matches >= stats.matches) ||
         stats.rep_matches == stats.matches);
    features.rep = config.rep && rep_worthwhile;
    // One context is exactly the unmodelled case (same table, plus a bitmap),
    // so contexts are only worth it from two up to six. Only used for
    // lit_ctx_bits <= 3: order-1 always goes through the benefit estimate.
    features.lit_ctx = config.lit_ctx_bits > 0 && stats.size >= (1u << 20) &&
                       stats.literals >= (64u << 10) && contexts >= 2 && contexts <= 6;
    return features;
}

// Builds the per-stream and per-context tables of one block. With an entropy
// backend the model stage runs there (the CUDA adapter does the histograms and
// normalize on the device); the direct CPU code is the reference and the
// fallback when the backend declines.
[[nodiscard]] ModelOutcome build_block_models(Backend* backend, const TokenStreams& streams,
                                              std::uint8_t ctx_bits, bool lit_ctx,
                                              bool sparse_tables, std::uint8_t stream_mask,
                                              std::array<FrequencyTable, kStreamCount>& tables,
                                              LitModel& lit) {
    if (backend != nullptr) {
        LitTables lit_tables;
        ModelJob job{std::span<const std::vector<std::byte>>(streams.data),
                     std::span<const std::uint32_t>(streams.segment_sizes[0]), ctx_bits,
                     lit_ctx};
        job.sparse_tables = sparse_tables;
        const ModelOutcome outcome = backend->build_models(job, tables, lit_tables);
        if (outcome.error == BackendError::kOk) {
            lit.ctx_bits = lit_tables.ctx_bits;
            lit.presence = lit_tables.presence;
            lit.tables = lit_tables.tables;
            return outcome;
        }
        tables = {};
        lit = LitModel{};
    }
    for (std::size_t index = 1; index < kStreamCount; ++index) {
        if ((stream_mask & stream_bit(index)) == 0) {
            continue;
        }
        const Status status = build_table(streams.data[index], tables[index]);
        if (!ok(status)) {
            return {BackendError::kOk, status};
        }
    }
    if ((stream_mask & stream_bit(0)) != 0) {
        if (lit_ctx) {
            const Status status = build_lit_model(streams, ctx_bits, sparse_tables, lit);
            if (!ok(status)) {
                return {BackendError::kOk, status};
            }
        } else {
            const Status status = build_table(streams.data[0], tables[0]);
            if (!ok(status)) {
                return {BackendError::kOk, status};
            }
        }
    }
    return {BackendError::kOk, Status::kOk};
}

// --- entropy estimate of a feature combination ------------------------------
//
// For a block above kAutoTrialLimit all four REP x LIT_CTX combinations are
// compared by their estimated payload size instead of trusting the heuristic:
// the Shannon entropy of every stream histogram plus the fixed costs the real
// packer pays anyway - one 512-byte table per present table, a frame header
// (4 + 8*lanes) per non-empty (stream, segment), an 8-byte directory record per
// (stream, segment), and the LIT presence bitmap. The histograms are
// accumulated straight from the token list, so no stream is built and no rANS
// frame is encoded for a losing candidate; the winner is packed exactly once.

inline constexpr std::uint32_t kNoSegment = 0xFFFFFFFFu;

// The winner replaces the heuristic only when it is cheaper by at least this
// fraction: below it the estimate is not trusted over the heuristic.
inline constexpr double kEstimateMargin = 0.003;  // 0.3%

struct StreamEstimate {
    std::array<std::array<std::uint64_t, rans::kSymbols>, kStreamCount> symbols{};
    std::array<std::uint32_t, kStreamCount> non_empty_segments{};
    std::array<std::uint32_t, kStreamCount> last_segment{};
    // Heap: up to 256 contexts of 256 counters.
    std::vector<std::array<std::uint64_t, rans::kSymbols>> lit;
    std::vector<std::uint64_t> lit_totals;
    std::uint64_t lit_total = 0;
    std::uint32_t lit_non_empty_segments = 0;
    std::uint32_t lit_last_segment = kNoSegment;

    StreamEstimate() {
        last_segment.fill(kNoSegment);
    }
};

void add_stream_symbol(StreamEstimate& estimate, std::size_t stream, std::uint32_t segment,
                       std::uint8_t value) {
    ++estimate.symbols[stream][value];
    if (estimate.last_segment[stream] != segment) {
        estimate.last_segment[stream] = segment;
        ++estimate.non_empty_segments[stream];
    }
}

void add_lz_stream(StreamEstimate& estimate, std::size_t stream, std::uint32_t segment,
                   std::uint32_t value) {
    if (value < 255) {
        add_stream_symbol(estimate, stream, segment, static_cast<std::uint8_t>(value));
        return;
    }
    add_stream_symbol(estimate, stream, segment, 255);
    std::uint32_t rest = value - 255;
    while (rest >= 0x80) {
        add_stream_symbol(estimate, stream, segment, static_cast<std::uint8_t>((rest & 0x7Fu) | 0x80u));
        rest >>= 7;
    }
    add_stream_symbol(estimate, stream, segment, static_cast<std::uint8_t>(rest));
}

// Histograms of the streams build_streams() would produce for `tokens`.
void accumulate_estimate(const std::vector<Token>& tokens, std::span<const std::byte> data,
                         bool rep, std::uint8_t segment_shift, std::uint8_t ctx_bits,
                         StreamEstimate& estimate) {
    estimate.lit.assign(std::size_t{1} << ctx_bits, {});
    estimate.lit_totals.assign(std::size_t{1} << ctx_bits, 0);
    std::uint8_t previous = 0;
    std::uint32_t lit_segment = kNoSegment;
    for (const Token& token : tokens) {
        const std::uint32_t segment = segment_of(token.position, segment_shift);
        if (token.kind == Token::Kind::kLiteralRun) {
            // An empty run carries no literal: it must not break the context
            // chain, exactly like for_each_lit_context, which only restarts at
            // a segment boundary between real literals.
            if (token.length > 0 && segment != lit_segment) {
                lit_segment = segment;
                previous = 0;
            }
            for (std::uint32_t offset = 0; offset < token.length; ++offset) {
                const std::uint8_t value = byte_value(data[token.position + offset]);
                const std::uint8_t context =
                    ctx_bits == 0 ? std::uint8_t{0} : static_cast<std::uint8_t>(previous >> (8 - ctx_bits));
                ++estimate.lit[context][value];
                ++estimate.lit_totals[context];
                ++estimate.lit_total;
                if (estimate.lit_last_segment != segment) {
                    estimate.lit_last_segment = segment;
                    ++estimate.lit_non_empty_segments;
                }
                previous = value;
            }
            add_lz_stream(estimate, to_index(StreamIndex::kLl), segment, token.length);
        } else {
            add_lz_stream(estimate, to_index(StreamIndex::kMl), segment, token.length - lz::kMinMatch);
            const std::uint32_t dcode = token.distance - 1;
            const std::uint8_t d0 = static_cast<std::uint8_t>(dcode & 0xFFu);
            const std::uint8_t d1 = static_cast<std::uint8_t>((dcode >> 8) & 0xFFu);
            const std::uint8_t d2 = static_cast<std::uint8_t>((dcode >> 16) & 0xFFu);
            if (rep) {
                const std::uint8_t code =
                    static_cast<std::uint8_t>(token.rep_index >= 0 ? token.rep_index : 4);
                add_stream_symbol(estimate, to_index(StreamIndex::kRep), segment, code);
                if (token.rep_index < 0) {
                    add_stream_symbol(estimate, to_index(StreamIndex::kD0), segment, d0);
                    add_stream_symbol(estimate, to_index(StreamIndex::kD1), segment, d1);
                    add_stream_symbol(estimate, to_index(StreamIndex::kD2), segment, d2);
                }
            } else {
                add_stream_symbol(estimate, to_index(StreamIndex::kD0), segment, d0);
                add_stream_symbol(estimate, to_index(StreamIndex::kD1), segment, d1);
                add_stream_symbol(estimate, to_index(StreamIndex::kD2), segment, d2);
            }
        }
    }
}

[[nodiscard]] double entropy_bytes(std::span<const std::uint64_t> histogram, std::uint64_t total) {
    if (total == 0) {
        return 0.0;
    }
    double bits = 0.0;
    for (const std::uint64_t count : histogram) {
        if (count != 0) {
            bits += static_cast<double>(count) * std::log2(static_cast<double>(total) / static_cast<double>(count));
        }
    }
    return bits / 8.0;
}

[[nodiscard]] bool histogram_empty(const std::array<std::uint64_t, rans::kSymbols>& histogram) {
    return std::all_of(histogram.begin(), histogram.end(), [](std::uint64_t count) { return count == 0; });
}

// Estimated payload of one variant, in bytes.
[[nodiscard]] double estimate_payload(const StreamEstimate& estimate, bool lit_ctx,
                                      std::uint8_t ctx_bits, std::uint32_t lanes,
                                      std::uint32_t segments, bool sparse_tables) {
    // Table cost is aggregated over the block, exactly like pack_block decides
    // it: min(sum of the sparse sizes, 512 per table) when sparse is allowed.
    std::size_t sparse_total = 0;
    std::size_t table_total = 0;
    const auto add_table = [&](const std::array<std::uint64_t, rans::kSymbols>& histogram) {
        if (histogram_empty(histogram)) {
            return;
        }
        std::size_t present = 0;
        for (const std::uint64_t count : histogram) {
            if (count != 0) {
                ++present;
            }
        }
        sparse_total += kSymbolBitmapBytes + 2 * present;
        ++table_total;
    };

    const double frame = 4.0 + 8.0 * static_cast<double>(lanes);
    std::size_t present_streams = 0;
    double bytes = static_cast<double>(kHeaderSize);

    if (estimate.lit_total > 0) {
        ++present_streams;
        const std::size_t context_count = std::size_t{1} << ctx_bits;
        if (lit_ctx) {
            bytes += static_cast<double>(detail::lit_presence_size(ctx_bits));
            const std::uint64_t lit0 = estimate.lit_totals[0];  // before pooling
            // The encoder's deterministic selection, on a copy of the estimate
            // histograms (the selection may normalise context 0).
            std::vector<std::array<std::uint64_t, rans::kSymbols>> histograms = estimate.lit;
            std::vector<std::uint64_t> totals = estimate.lit_totals;
            std::array<std::uint8_t, detail::kLitPresenceBytes> presence{};
            detail::lit_select_contexts(histograms, totals, ctx_bits, sparse_tables, presence);

            // Context 0 (possibly the pooled order-0 model) codes its own
            // literals and every escaped one; a present context codes its own.
            const double pooled = entropy_bytes(histograms[0], totals[0]);
            double coded = 0.0;
            if (totals[0] != 0) {
                add_table(histograms[0]);
                coded += static_cast<double>(lit0) * pooled / static_cast<double>(totals[0]);
            }
            for (std::size_t context = 1; context < context_count; ++context) {
                if (totals[context] == 0) {
                    continue;
                }
                if (detail::lit_present(presence.data(), context) != 0) {
                    coded += entropy_bytes(histograms[context], totals[context]);
                    add_table(histograms[context]);
                } else {
                    // Escape to context 0 (order-1); unreachable for k <= 3.
                    coded += static_cast<double>(totals[context]) * pooled /
                             static_cast<double>(totals[0]);
                }
            }
            bytes += coded;
        } else {
            std::array<std::uint64_t, rans::kSymbols> pooled{};
            for (std::size_t context = 0; context < context_count; ++context) {
                for (std::size_t symbol = 0; symbol < rans::kSymbols; ++symbol) {
                    pooled[symbol] += estimate.lit[context][symbol];
                }
            }
            add_table(pooled);
            bytes += entropy_bytes(pooled, estimate.lit_total);
        }
        bytes += static_cast<double>(estimate.lit_non_empty_segments) * frame;
    }

    for (std::size_t stream = 1; stream < kStreamCount; ++stream) {
        const auto& histogram = estimate.symbols[stream];
        if (histogram_empty(histogram)) {
            continue;
        }
        ++present_streams;
        std::uint64_t total = 0;
        for (const std::uint64_t count : histogram) {
            total += count;
        }
        add_table(histogram);
        bytes += entropy_bytes(histogram, total) +
                 static_cast<double>(estimate.non_empty_segments[stream]) * frame;
    }
    bytes += sparse_tables
                 ? static_cast<double>(std::min(sparse_total, kDenseTableBytes * table_total))
                 : static_cast<double>(kDenseTableBytes * table_total);
    // Directory: one 8-byte record per (present stream, segment).
    bytes += static_cast<double>(present_streams * segments * 8);
    return bytes;
}

// Chooses among the four REP x LIT_CTX combinations (restricted to what the
// configuration allows) by estimate_payload(). Returns up to `limit` candidates
// ordered by ascending estimated cost (best first). For limit == 1 the original
// single-candidate decision is preserved (heuristic fallback when the estimate
// margin is not met; order-1 always trusts the estimate).
[[nodiscard]] std::vector<Features> choose_features_estimated(const std::vector<Token>& tokens,
                                                             const std::vector<Token>& expanded,
                                                             bool expansion_differs,
                                                             std::span<const std::byte> data,
                                                             const BlockStats& stats,
                                                             const Config& config,
                                                             std::size_t presence,
                                                             std::uint32_t segments,
                                                             std::size_t limit) {
    StreamEstimate rep_estimate;
    accumulate_estimate(tokens, data, true, config.segment_shift, config.lit_ctx_bits, rep_estimate);
    StreamEstimate plain_estimate;
    accumulate_estimate(expansion_differs ? expanded : tokens, data, false, config.segment_shift,
                        config.lit_ctx_bits, plain_estimate);

    struct Scored {
        double cost = 0.0;
        Features features{};
    };
    std::vector<Scored> scored;
    scored.reserve(4);
    for (const bool rep : {false, true}) {
        if (rep && !config.rep) {
            continue;
        }
        for (const bool lit_ctx : {false, true}) {
            if (lit_ctx && config.lit_ctx_bits == 0) {
                continue;
            }
            const double cost = estimate_payload(rep ? rep_estimate : plain_estimate, lit_ctx,
                                                 config.lit_ctx_bits, config.lanes, segments,
                                                 config.sparse_tables);
            scored.push_back(Scored{cost, Features{rep, lit_ctx}});
        }
    }
    std::stable_sort(scored.begin(), scored.end(),
                     [](const Scored& a, const Scored& b) { return a.cost < b.cost; });

    if (scored.empty()) {
        return {};
    }
    if (limit <= 1) {
        if (config.lit_ctx_bits >= 4) {
            return {scored.front().features};
        }
        const double best_cost = scored[0].cost;
        const double second_cost = scored.size() > 1 ? scored[1].cost
                                                     : std::numeric_limits<double>::infinity();
        if (best_cost * (1.0 + kEstimateMargin) <= second_cost) {
            return {scored.front().features};
        }
        return {choose_features(stats, presence, config)};
    }

    std::vector<Features> out;
    const std::size_t n = std::min(limit, scored.size());
    out.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        out.push_back(scored[i].features);
    }
    return out;
}

// Buffers reused across pack_block calls: the per-lane encoder regions and the
// assembled frame keep their capacity instead of being reallocated per
// segment and per candidate.
struct PackScratch {
    EncoderOutput encoded;
    std::vector<std::byte> frame;
};

// Entropy-codes one block: tables (LIT per context when lit_ctx), directory and
// frames. The feature choice only affects this stage; the token streams come
// from the LZ parse.
[[nodiscard]] Status pack_block(const TokenStreams& streams, const BlockHeader& base, bool lit_ctx,
                                std::uint8_t ctx_bits, std::uint32_t lanes, bool allow_sparse,
                                Backend* entropy_backend, PackScratch& scratch,
                                std::vector<std::byte>& out) {
    BlockHeader header = base;
    header.stream_mask = stream_mask_of(streams);
    header.flags = base.flags;
    if ((header.stream_mask & stream_bit(to_index(StreamIndex::kRep))) != 0) {
        header.flags = static_cast<std::uint8_t>(header.flags | kHdrFlagRep);
    }
    if (lit_ctx) {
        header.flags = static_cast<std::uint8_t>(header.flags | kHdrFlagLitCtx);
    }
    const std::uint32_t segments = header.num_segments;

    const rans::CoderParams params;
    std::array<FrequencyTable, kStreamCount> tables{};
    LitModel lit_model;
    const ModelOutcome model_outcome = build_block_models(
        entropy_backend, streams, ctx_bits, lit_ctx, allow_sparse, header.stream_mask, tables,
        lit_model);
    if (!ok(model_outcome.status)) {
        return model_outcome.status;
    }
    const std::size_t context_count = std::size_t{1} << ctx_bits;

    // One sparse/dense decision for the whole block (the flag is block-wide):
    // the sparse layout wins when the bitmaps plus the present frequencies of
    // every table are smaller than 512 bytes per table. Only a configuration
    // that allows it may produce the flag, so the parameter block always
    // carries it.
    bool sparse = false;
    if (allow_sparse) {
        std::size_t sparse_total = 0;
        std::size_t table_total = 0;
        const auto add_table = [&sparse_total, &table_total](const rans::FrequencyTable& table) {
            sparse_total += table_size(table, true);
            ++table_total;
        };
        for (std::size_t index = 0; index < kStreamCount; ++index) {
            if ((header.stream_mask & stream_bit(index)) == 0) {
                continue;
            }
            if (index == 0 && lit_ctx) {
                for (std::size_t context = 0; context < context_count; ++context) {
                    if (lit_model.has_table(context)) {
                        add_table(lit_model.tables[context]);
                    }
                }
            } else {
                add_table(tables[index]);
            }
        }
        sparse = table_total != 0 && sparse_total < kDenseTableBytes * table_total;
        if (sparse) {
            header.flags = static_cast<std::uint8_t>(header.flags | kHdrFlagSparseTables);
        }
    }

    // A backend encodes from the seam's models, so the CPU encoder models are
    // only built for the direct path. They depend only on a table and the
    // parameters, so they are built once per stream (once per LIT context)
    // instead of per segment. This is also the single table-validation point
    // of the frame loop.
    const bool use_backend = entropy_backend != nullptr;
    std::array<rans::EncodeModel, kStreamCount> encode_models{};
    std::optional<std::vector<rans::EncodeModel>> lit_encode_models;
    if (!use_backend) {
        for (std::size_t index = 0; index < kStreamCount; ++index) {
            if ((header.stream_mask & stream_bit(index)) == 0) {
                continue;
            }
            if (index == 0 && lit_ctx) {
                continue;  // LIT is coded per context below
            }
            if (rans::build_encode_model(tables[index], params, encode_models[index]) !=
                rans::Status::kOk) {
                return Status::kInvalid;
            }
        }
        if (lit_ctx) {
            lit_encode_models.emplace(context_count);
            for (std::size_t context = 0; context < context_count; ++context) {
                if (!lit_model.has_table(context)) {
                    continue;
                }
                if (rans::build_encode_model(lit_model.tables[context], params,
                                             (*lit_encode_models)[context]) !=
                    rans::Status::kOk) {
                    return Status::kInvalid;
                }
            }
        }
    }

    // Fixed prefix: header, optional LIT presence bitmap, frequency tables and
    // a zeroed directory that is patched once each frame is encoded.
    const std::vector<std::byte> header_bytes = encode_block_header(header);
    const std::size_t stream_count = popcount(header.stream_mask);
    const std::size_t entry_count = stream_count * static_cast<std::size_t>(segments);
    out.clear();
    out.reserve(header_bytes.size() + stream_count * kTableBytes + entry_count * 8);
    out.insert(out.end(), header_bytes.begin(), header_bytes.end());

    if (lit_ctx) {
        const std::size_t bitmap_bytes = detail::lit_presence_size(ctx_bits);
        for (std::size_t byte = 0; byte < bitmap_bytes; ++byte) {
            out.push_back(static_cast<std::byte>(lit_model.presence[byte]));
        }
    }
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if ((header.stream_mask & stream_bit(index)) == 0) {
            continue;
        }
        if (index == 0 && lit_ctx) {
            for (std::size_t context = 0; context < context_count; ++context) {
                if (lit_model.has_table(context)) {
                    append_table(lit_model.tables[context], sparse, out);
                }
            }
        } else {
            append_table(tables[index], sparse, out);
        }
    }
    const std::size_t directory_offset = out.size();
    out.resize(directory_offset + entry_count * 8, std::byte{0});

    // One backend job for the whole block when a backend is supplied: every
    // (stream, segment) slice is a frame in a scratch payload (its slot is the
    // worst case of the encoder), and the actual bytes are appended in
    // directory order afterwards. Without a backend the CPU path encodes each
    // slice directly with its precomputed encoder model. The staging vectors
    // stay at function scope because the shared directory loop fills them, but
    // they are only reserved for the backend path.
    ContextModel context_model;
    if (use_backend && lit_ctx) {
        context_model.ctx_bits = ctx_bits;
        context_model.presence = std::span<const std::uint8_t>(
            lit_model.presence.data(), detail::lit_presence_size(ctx_bits));
        context_model.tables =
            std::span<const rans::FrequencyTable>(lit_model.tables.data(), context_count);
    }

    struct PendingEncode {
        std::uint32_t raw_size = 0;
        std::uint32_t slot = 0;
        std::uint32_t slot_size = 0;  // worst-case frame size reserved at `slot`
        std::size_t entry = 0;        // index of the directory record
    };
    std::vector<EncodeFrameJob> frame_jobs;
    std::vector<PendingEncode> pending;
    if (use_backend) {
        frame_jobs.reserve(entry_count);
        pending.reserve(entry_count);
    }
    std::uint64_t slot_total = 0;
    std::uint64_t total_symbols = 0;
    std::size_t entry_index = 0;  // directory record of the current slice
    // Reused across segments and calls: the per-lane regions and the frame
    // buffer keep their capacity instead of being reallocated.
    EncoderOutput& encoded = scratch.encoded;
    std::vector<std::byte>& frame = scratch.frame;
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if ((header.stream_mask & stream_bit(index)) == 0) {
            continue;
        }
        const std::vector<std::byte>& stream = streams.data[index];
        const std::vector<std::uint32_t>& segment_sizes = streams.segment_sizes[index];
        std::size_t offset = 0;
        for (std::uint32_t segment = 0; segment < segments; ++segment) {
            const std::uint32_t raw_size = segment_sizes[segment];
            if (raw_size != 0) {
                const std::span<const std::byte> slice(stream.data() + offset, raw_size);
                if (use_backend) {
                    EncodeFrameJob job;
                    job.table_index = static_cast<std::uint32_t>(index);
                    job.context = (index == 0 && lit_ctx) ? &context_model : nullptr;
                    job.symbols = slice;
                    // Worst case of the encoder: header plus two payload bytes per symbol.
                    const std::uint64_t slot_size = 4 + 8ull * lanes + 2ull * raw_size;
                    if (slot_size > std::numeric_limits<std::uint32_t>::max() - slot_total) {
                        return Status::kInvalid;  // the seam addresses slots with u32
                    }
                    job.out_offset = static_cast<std::uint32_t>(slot_total);
                    frame_jobs.push_back(job);
                    pending.push_back(PendingEncode{raw_size, job.out_offset,
                                                    static_cast<std::uint32_t>(slot_size),
                                                    entry_index});
                    slot_total += slot_size;
                    total_symbols += raw_size;
                } else {
                    std::byte* record = out.data() + directory_offset + entry_index * 8;
                    store_u32_le(record, raw_size);
                    Status status = Status::kInvalid;
                    if (index == 0 && lit_ctx) {
                        status =
                            encode_lit(slice, lit_model, *lit_encode_models, params, lanes, encoded);
                    } else {
                        status = from_rans_status(
                            rans::encode_with_model(slice, encode_models[index], lanes, encoded));
                    }
                    if (!ok(status)) {
                        return status;
                    }
                    if (rans::write_frame(encoded, raw_size, frame) != rans::Status::kOk) {
                        return Status::kInvalid;
                    }
                    if (frame.size() > std::numeric_limits<std::uint32_t>::max()) {
                        return Status::kInvalid;
                    }
                    store_u32_le(record + 4, static_cast<std::uint32_t>(frame.size()));
                    // `record` is dead after this insert may reallocate `out`.
                    out.insert(out.end(), frame.begin(), frame.end());
                }
            } else if (!use_backend) {
                std::byte* record = out.data() + directory_offset + entry_index * 8;
                store_u32_le(record, 0);
            }
            ++entry_index;
            offset += raw_size;
        }
        if (offset != stream.size()) {
            return Status::kInvalid;
        }
    }
    if (entry_index != entry_count) {
        return Status::kInvalid;
    }
    if (use_backend) {
        if (slot_total > std::numeric_limits<std::uint32_t>::max()) {
            return Status::kInvalid;  // the seam addresses slots with u32
        }
        std::vector<std::byte> slot_buffer(static_cast<std::size_t>(slot_total));
        std::vector<std::uint32_t> written(pending.size(), 0);
        if (!frame_jobs.empty()) {
            const EncodeJob job{lanes, std::span<const rans::FrequencyTable>(tables), frame_jobs,
                                total_symbols, written};
            const EncodeOutcome outcome = encode_with_backend(entropy_backend, job, slot_buffer);
            if (!ok(outcome.status)) {
                return outcome.status;
            }
        }

        // Assemble the frames in directory order. `record` is re-fetched after
        // every insert because it may reallocate `out`.
        for (std::size_t index = 0; index < pending.size(); ++index) {
            const PendingEncode& item = pending[index];
            const std::uint32_t frame_size = written[index];
            // A backend is untrusted: its frame must fit the slot reserved for it.
            if (frame_size == 0 || frame_size > item.slot_size) {
                return Status::kInvalid;
            }
            std::byte* record = out.data() + directory_offset + item.entry * 8;
            store_u32_le(record, item.raw_size);
            store_u32_le(record + 4, frame_size);
            out.insert(out.end(), slot_buffer.begin() + item.slot,
                       slot_buffer.begin() + item.slot + frame_size);
        }
    }
    return Status::kOk;
}

// Whether a match really reproduces the input: the decoder copies the source
// forward, so an overlapping match is periodic with period `distance` and
// every destination byte must equal the input byte `distance` back. memcmp is
// exact only when the ranges do not overlap; overlapping matches compare byte
// by byte (the source may reach into the region being written).
[[nodiscard]] bool match_reproduces(std::span<const std::byte> data, const Token& token) noexcept {
    const std::byte* const destination = data.data() + token.position;
    const std::byte* const source = destination - token.distance;
    if (token.distance >= token.length) {
        return std::memcmp(destination, source, token.length) == 0;
    }
    for (std::uint32_t index = 0; index < token.length; ++index) {
        if (destination[index] != source[index]) {
            return false;
        }
    }
    return true;
}

// Cheap trust check of a backend-produced token sequence: positions are
// monotone and gapless, the tokens cover the block exactly, they spell the §5
// grammar (a literal run opens the sequence and precedes every match, no two
// runs in a row, no tail run at the block end), every token stays in bounds,
// every match is representable and every match reproduces the input bytes.
// The CPU parser guarantees all of it; a backend is untrusted, and a garbage
// sequence would underflow stats_of, index past the streams in build_streams
// or decode to different bytes than the ones it was parsed from.
[[nodiscard]] bool tokens_are_consistent(const std::vector<Token>& tokens,
                                        std::span<const std::byte> data,
                                        std::uint8_t segment_shift,
                                        std::uint32_t max_window) noexcept {
    const std::uint32_t size = static_cast<std::uint32_t>(data.size());
    const std::uint32_t segments = num_segments(size, segment_shift);
    std::uint32_t reps[4] = {1, 1, 1, 1};  // the decoder's MTF state
    std::uint64_t cursor = 0;
    bool expect_literal = true;
    for (const Token& token : tokens) {
        if (token.position != cursor || token.position >= size) {
            // Monotone, gapless, and no token may start at or after the block
            // end (a zero-length tail there would index past the streams).
            return false;
        }
        // Token grammar of docs/DGLZ2.md §5: the decoder reads one LL value
        // per match, so the sequence is exactly L M L M ... with the runs
        // possibly empty and the trailing run optional.
        if ((token.kind == Token::Kind::kLiteralRun) != expect_literal) {
            return false;
        }
        const std::uint64_t end = static_cast<std::uint64_t>(token.position) + token.length;
        if (end > size) {
            return false;
        }
        if (token.length != 0 && segment_of(token.position, segment_shift) >= segments) {
            return false;
        }
        if (token.kind == Token::Kind::kMatch) {
            // A REP match may be as short as kMinMatch (3): it spends no
            // distance bytes. A new-distance match needs kMinMatchEnc (4).
            const std::uint32_t min_length =
                token.rep_index >= 0 ? lz::kMinMatch : lz::kMinMatchEnc;
            if (token.length < min_length || token.distance == 0 ||
                token.distance > token.position || token.distance > max_window ||
                token.rep_index < -1 ||
                token.rep_index >= static_cast<std::int8_t>(kRepCount)) {
                return false;
            }
            if (!match_reproduces(data, token)) {
                return false;  // the decoder would write other bytes here
            }
            expect_literal = true;
            if (token.rep_index >= 0) {
                const std::size_t index = static_cast<std::size_t>(token.rep_index);
                if (reps[index] != token.distance) {
                    return false;  // the REP code must match the MTF state
                }
                for (std::size_t earlier = 0; earlier < index; ++earlier) {
                    if (reps[earlier] == token.distance) {
                        return false;  // not the canonical (earliest) slot
                    }
                }
                const std::uint32_t chosen = reps[index];
                for (std::size_t slot = index; slot > 0; --slot) {
                    reps[slot] = reps[slot - 1];
                }
                reps[0] = chosen;
            } else {
                for (std::size_t slot = 3; slot > 0; --slot) {
                    reps[slot] = reps[slot - 1];
                }
                reps[0] = token.distance;
            }
        } else if (token.kind == Token::Kind::kLiteralRun) {
            expect_literal = false;
        } else {
            return false;
        }
        cursor = end;
    }
    return cursor == size;
}

// Runs the optional accelerated parse backend for one block; a backend that
// declines, fails or returns an inconsistent token sequence is replaced by the
// CPU parser, which is also the default. The parse itself has no data errors on
// an already validated block, so any non-ok outcome simply falls back.
[[nodiscard]] std::vector<Token> parse_with_backend(ParseBackend* parse_backend,
                                                    std::span<const std::byte> data,
                                                    const ParseOptions& options,
                                                    std::uint8_t segment_shift) {
    if (parse_backend != nullptr) {
        ParseJob job;
        job.data = data;
        job.options = options;
        std::vector<Token> tokens;
        ParseOutcome outcome;
        try {
            outcome = parse_backend->parse(job, tokens);
        } catch (...) {
            // The seam contract says parse() must not throw; a broken
            // implementation is a backend failure, never an escaping exception.
            outcome = ParseOutcome{BackendError::kDeviceError, Status::kOk};
        }
        if (outcome.error == BackendError::kOk && ok(outcome.status) &&
            (!tokens.empty() || data.empty()) &&
            tokens_are_consistent(tokens, data, segment_shift, options.max_window)) {
            // An empty or inconsistent sequence cannot be a real parse: a
            // buggy backend falls back instead of producing a corrupt payload.
            return tokens;
        }
    }
    return parse(data, options);
}

Result compress_impl(std::span<const std::byte> data, const Config& config,
                     Backend* entropy_backend, ParseBackend* parse_backend,
                     const MatchFinderParams* match_finder_override = nullptr) {
    if (data.empty()) {
        return {Status::kInvalid, {}};
    }
    if (data.size() > std::numeric_limits<std::uint32_t>::max()) {
        return {Status::kInvalid, {}};
    }
    const Status config_status = config.validate();
    if (!ok(config_status)) {
        return {config_status, {}};
    }
    if (data.size() > config.max_block_size) {
        return {Status::kInvalid, {}};
    }

    const bool optimal_active =
        config.parse_mode == ParseMode::kOptimal ||
        (config.parse_mode == ParseMode::kAuto && (config.max || config.ultra_match));
    std::vector<std::uint32_t> windows;
    if (config.optimal_window_trial && optimal_active) {
        const auto add_window = [&](std::uint32_t window) {
            if (window < 64 || window > 65536) {
                return;
            }
            if (std::find(windows.begin(), windows.end(), window) == windows.end()) {
                windows.push_back(window);
            }
        };
        add_window(config.optimal_window);  // original order / tie-break anchor
        add_window(16384);
        add_window(65536);
    } else {
        windows.push_back(config.optimal_window);
    }

    std::vector<std::byte> best_payload;
    bool have_best_payload = false;
    for (const std::uint32_t window : windows) {
        Config window_config = config;
        window_config.optimal_window = window;
        ParseOptions parse_options = parse_options_for(window_config);
        if (match_finder_override != nullptr) {
            parse_options.match_finder = *match_finder_override;
        }
        const std::vector<Token> tokens =
            parse_with_backend(parse_backend, data, parse_options, window_config.segment_shift);
        const BlockStats stats = stats_of(tokens, static_cast<std::uint32_t>(data.size()));

        BlockHeader base;
        base.version = kFormatVersion;
        base.flags = kHdrFlagWindowBlock;
        base.uncompressed_size = static_cast<std::uint32_t>(data.size());
        base.segment_shift = window_config.segment_shift;
        base.num_segments =
            num_segments(static_cast<std::uint32_t>(data.size()), window_config.segment_shift);

        // A match of length 3 (only a repeated match can be that short) has no
        // representation once REP is dropped: it is expanded into literals only
        // for a candidate that actually drops REP, and at most once.
        std::vector<Token> expanded;
        BlockStats expanded_stats;
        bool expanded_ready = false;
        const auto expanded_view = [&]() -> const std::vector<Token>& {
            if (!expanded_ready) {
                expanded_ready = true;
                (void)expand_short_matches(tokens, expanded);
                expanded_stats = stats_of(expanded, stats.size);
            }
            return expanded;
        };

        // Candidate feature sets: forced, an exact two-way trial for small blocks,
        // or the estimate (with the heuristic as its fallback) for large ones.
        std::vector<Features> candidates;
        if (!window_config.adaptive) {
            candidates.push_back({window_config.rep, window_config.lit_ctx_bits > 0});
        } else if (data.size() <= kAutoTrialLimit) {
            // Small blocks: exact trial is cheap, so try all four REP x LIT_CTX
            // combinations (deduped when a feature is disabled by config).
            candidates.push_back({false, false});  // wins ties (simpler payload)
            candidates.push_back({true, false});
            candidates.push_back({false, true});
            candidates.push_back({true, true});
            std::vector<Features> deduped;
            for (const Features& f : candidates) {
                if ((f.rep && !window_config.rep) ||
                    (f.lit_ctx && window_config.lit_ctx_bits == 0)) {
                    continue;
                }
                bool seen = false;
                for (const Features& d : deduped) {
                    if (d == f) {
                        seen = true;
                        break;
                    }
                }
                if (!seen) {
                    deduped.push_back(f);
                }
            }
            candidates.swap(deduped);
        } else {
            // Context presence needs the literal order and the segment bounds
            // only, not a full token-stream build.
            std::vector<std::byte> literals;
            std::vector<std::uint32_t> lit_segments;
            if (!collect_lit(tokens, data, window_config.segment_shift, base.num_segments,
                             stats.literals, literals, lit_segments)) {
                return {Status::kInvalid, {}};
            }
            std::array<std::uint8_t, detail::kLitPresenceBytes> presence{};
            const std::size_t context_count_present =
                window_config.lit_ctx_bits > 0
                    ? lit_presence(literals, lit_segments, window_config.lit_ctx_bits, presence)
                    : 0;
            const bool has_short = stats.short_matches > 0;
            const std::vector<Features> estimated = choose_features_estimated(
                tokens, has_short ? expanded_view() : tokens, has_short, data, stats,
                window_config, context_count_present, base.num_segments, /*limit=*/4);
            candidates.insert(candidates.end(), estimated.begin(), estimated.end());
        }

        TokenStreams streams;
        std::vector<std::byte> best;
        std::vector<std::byte> packed;
        PackScratch pack_scratch;
        Features packed_features{};
        bool have_best = false;
        for (const Features& features : candidates) {
            const bool use_expanded = !features.rep && stats.short_matches > 0;
            const std::vector<Token>& token_list = use_expanded ? expanded_view() : tokens;
            const BlockStats& token_stats = use_expanded ? expanded_stats : stats;
            const Status stream_status =
                build_streams(token_list, data, window_config, features.rep, streams, token_stats);
            if (!ok(stream_status)) {
                return {stream_status, {}};
            }
            const Status pack_status =
                pack_block(streams, base, features.lit_ctx, window_config.lit_ctx_bits,
                           window_config.lanes, window_config.sparse_tables, entropy_backend,
                           pack_scratch, packed);
            if (!ok(pack_status)) {
                return {pack_status, {}};
            }
            if (!have_best || packed.size() < best.size()) {
                best.swap(packed);
                have_best = true;
                packed_features = features;
            }
        }

        if (!have_best_payload || best.size() < best_payload.size()) {
            best_payload = std::move(best);
            have_best_payload = true;
        }
    }
    return {Status::kOk, std::move(best_payload)};
}

// --- decoder ---------------------------------------------------------------

// Sequential reader over one entropy-decoded stream.
class StreamReader {
public:
    enum class Error {
        kNone,
        kTruncated,
        kInvalid,
    };

    explicit StreamReader(std::span<const std::byte> data) noexcept : data_(data) {}

    [[nodiscard]] bool exhausted() const noexcept {
        return cursor_ == data_.size();
    }

    Error read_byte(std::uint8_t& out) noexcept {
        if (cursor_ >= data_.size()) {
            return Error::kTruncated;
        }
        out = byte_value(data_[cursor_++]);
        return Error::kNone;
    }

    Error read_bytes(std::size_t count, std::span<const std::byte>& out) noexcept {
        if (count > data_.size() - cursor_) {
            return Error::kTruncated;
        }
        out = data_.subspan(cursor_, count);
        cursor_ += count;
        return Error::kNone;
    }

    // One LL/ML value: a byte below 255, or 0xFF followed by the canonical
    // LEB128 of (value - 255).
    Error read_value(std::uint32_t& out) noexcept {
        std::uint8_t first = 0;
        const Error first_error = read_byte(first);
        if (first_error != Error::kNone) {
            return first_error;
        }
        if (first < 255) {
            out = first;
            return Error::kNone;
        }
        const lz::VarintDecode decoded = lz::decode_uleb128(data_, cursor_);
        if (decoded.error == lz::VarintError::kTruncated) {
            return Error::kTruncated;
        }
        if (!decoded.ok()) {
            return Error::kInvalid;
        }
        const std::uint64_t total = 255ull + decoded.value;
        if (total > 0xFFFFFFFFull) {
            return Error::kInvalid;
        }
        out = static_cast<std::uint32_t>(total);
        return Error::kNone;
    }

private:
    std::span<const std::byte> data_;
    std::size_t cursor_ = 0;
};

Status decode_token_streams_impl(std::span<const std::byte> payload, std::uint32_t expected_size,
                                 const CodecParams& params, std::uint32_t max_block_size,
                                 Backend* entropy_backend, TokenBlock& out,
                                 std::uint64_t max_memory_bytes = 0,
                                 DecodeWorkspace* workspace = nullptr) {
    // Every scratch buffer of the block lives in the workspace: an external
    // one (batch decode) keeps its allocations across blocks, a local one
    // behaves exactly like the previous stack locals.
    DecodeWorkspace local;
    DecodeWorkspace& ws = workspace != nullptr ? *workspace : local;

    if (!is_supported_params_version(params.version)) {
        // Unknown version: a feature of a later format, not corruption (the
        // same domain as decode_params() and the DGLZ v1 decoder).
        return Status::kUnsupported;
    }
    if (!params.valid()) {
        return Status::kInvalid;
    }
    if (params.dist_mode != 0) {
        return Status::kUnsupported;
    }
    if (expected_size == 0 || max_block_size == 0 || expected_size > max_block_size) {
        return Status::kInvalid;
    }
    const std::uint32_t lanes = params.lanes;

    const std::optional<BlockHeader> parsed = decode_block_header(payload);
    if (!parsed.has_value()) {
        return Status::kInvalid;
    }
    const BlockHeader header = *parsed;
    if (header.uncompressed_size != expected_size) {
        return Status::kInvalid;
    }
    if ((header.flags & kHdrFlagTablePerSegment) != 0) {
        return Status::kUnsupported;
    }
    const bool rep = (header.flags & kHdrFlagRep) != 0;
    const bool lit_ctx = (header.flags & kHdrFlagLitCtx) != 0;
    const bool sparse_tables = (header.flags & kHdrFlagSparseTables) != 0;
    if (sparse_tables && (params.flags & kFlagSparseTables) == 0) {
        // The header may not enable what the parameter block forbids.
        return Status::kInvalid;
    }
    if (rep && (params.flags & kFlagRep) == 0) {
        return Status::kInvalid;
    }
    if (lit_ctx && (params.flags & kFlagLitCtx) == 0) {
        return Status::kInvalid;
    }
    if ((header.stream_mask & stream_bit(to_index(StreamIndex::kSlot))) != 0) {
        return Status::kUnsupported;  // SLOT is reserved for dist_mode != 0
    }
    if ((header.stream_mask & stream_bit(to_index(StreamIndex::kRep))) != 0 && !rep) {
        return Status::kInvalid;
    }

    std::size_t cursor = kHeaderSize;

    // The token streams are filled in place: when the workspace keeps them
    // from the previous block, their vectors keep their capacity.
    TokenStreams& streams = out.streams;
    for (std::vector<std::byte>& data : streams.data) {
        data.clear();
    }
    for (std::vector<std::uint32_t>& sizes : streams.segment_sizes) {
        sizes.clear();
    }
    streams.resize_segments(header.num_segments);

    // LIT context presence bitmap, then the context tables.
    LitModel& lit_model = ws.lit_model;
    lit_model.presence.fill(0);
    lit_model.ctx_bits = params.lit_ctx_bits;
    const std::size_t context_count = std::size_t{1} << params.lit_ctx_bits;
    const bool compact_lit = params.lit_ctx_bits >= 4;
    if (lit_ctx) {
        const std::size_t bitmap_bytes = detail::lit_presence_size(params.lit_ctx_bits);
        if (payload.size() - cursor < bitmap_bytes) {
            return Status::kTruncated;
        }
        for (std::size_t context = 0; context < context_count; ++context) {
            const std::uint8_t value = byte_value(payload[cursor + context / 8]);
            if ((value & (1u << (context % 8))) != 0) {
                lit_model.presence[context / 8] = static_cast<std::uint8_t>(
                    lit_model.presence[context / 8] | (1u << (context % 8)));
            }
        }
        const std::uint8_t last = byte_value(payload[cursor + bitmap_bytes - 1]);
        if (context_count % 8 != 0 && (last >> (context_count % 8)) != 0) {
            return Status::kInvalid;  // reserved bits of the bitmap
        }
        cursor += bitmap_bytes;

        // Only what this block uses is (re)sized: the vectors keep their
        // capacity across blocks and are overwritten, never cleared. Without
        // LIT_CTX nothing is built at all.
        lit_model.tables.resize(context_count);
        if (compact_lit) {
            // Compact model: 256 cum + 1024 coarse entries per context.
            if (lit_model.cum.size() < context_count * detail::kLitSymbols) {
                lit_model.cum.resize(context_count * detail::kLitSymbols);
            }
            if (lit_model.coarse.size() < context_count * detail::kLitCoarseBuckets) {
                lit_model.coarse.resize(context_count * detail::kLitCoarseBuckets);
            }
        } else if (lit_model.luts.size() < context_count) {
            lit_model.luts.resize(context_count);  // the v2 full-LUT behaviour
        }
    }

    // Reads one frequency table (dense or sparse, by the block flag) and
    // derives either the decode LUT (ctx_bits <= 3) or the compact cum+coarse
    // model (ctx_bits >= 4).
    const auto read_lit_table = [&](std::size_t context) -> Status {
        FrequencyTable& table = lit_model.tables[context];
        const Status status = read_table(payload, cursor, sparse_tables, table);
        if (!ok(status)) {
            return status;
        }
        rans::build_cum(table.freq, table.cum);
        if (!compact_lit) {
            if (rans::build_lut(table, rans::kScale, lit_model.luts[context]) != rans::Status::kOk) {
                return Status::kInvalid;
            }
            return Status::kOk;
        }
        std::uint16_t* const cum = lit_model.cum.data() + context * detail::kLitSymbols;
        std::uint16_t* const coarse = lit_model.coarse.data() + context * detail::kLitCoarseBuckets;
        if (detail::lit_build_cum(table.freq.data(), cum) != rans::kScale) {
            return Status::kInvalid;
        }
        detail::lit_build_coarse(cum, coarse);
        return Status::kOk;
    };

    // Reads one plain-stream table and derives its decode LUT.
    const auto read_codec_table = [&](FrequencyTable& table, DecodeTable& lut) -> Status {
        const Status status = read_table(payload, cursor, sparse_tables, table);
        if (!ok(status)) {
            return status;
        }
        rans::build_cum(table.freq, table.cum);
        if (rans::build_lut(table, rans::kScale, lut) != rans::Status::kOk) {
            return Status::kInvalid;
        }
        return Status::kOk;
    };

    std::array<FrequencyTable, kStreamCount> tables{};
    std::array<DecodeTable, kStreamCount>& luts = ws.luts;
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if ((header.stream_mask & stream_bit(index)) == 0) {
            continue;
        }
        if (index == to_index(StreamIndex::kLit) && lit_ctx) {
            for (std::size_t context = 0; context < context_count; ++context) {
                if (!lit_model.has_table(context)) {
                    continue;
                }
                const Status status = read_lit_table(context);
                if (!ok(status)) {
                    return status;
                }
            }
        } else {
            const Status status = read_codec_table(tables[index], luts[index]);
            if (!ok(status)) {
                return status;
            }
        }
    }

    const std::size_t entry_count = popcount(header.stream_mask) * static_cast<std::size_t>(header.num_segments);
    if (entry_count > (payload.size() - cursor) / 8) {
        return Status::kTruncated;
    }
    ws.directory.clear();
    ws.directory.resize(entry_count);
    std::vector<SegmentEntry>& directory = ws.directory;
    for (SegmentEntry& entry : directory) {
        entry.raw_size = load_u32_le(payload.data() + cursor);
        entry.comp_size = load_u32_le(payload.data() + cursor + 4);
        cursor += 8;
    }

    // First pass over the directory: validate every record (raw sizes, the
    // global raw budget and each frame size) before anything is reserved. A
    // corrupt payload must not trigger the reserves below.
    const std::size_t frame_header = 4 + 8 * static_cast<std::size_t>(lanes);
    std::array<std::uint64_t, kStreamCount> stream_sizes{};
    std::uint64_t raw_budget = 0;
    std::size_t entry_index = 0;
    std::size_t frame_cursor = cursor;  // first byte after the directory
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if ((header.stream_mask & stream_bit(index)) == 0) {
            continue;
        }
        std::uint64_t stream_total = 0;
        for (std::uint32_t segment = 0; segment < header.num_segments; ++segment) {
            const SegmentEntry entry = directory[entry_index++];
            if (entry.raw_size == 0 && entry.comp_size != 0) {
                return Status::kInvalid;
            }
            if (entry.raw_size > expected_size) {
                return Status::kInvalid;
            }
            stream_total += entry.raw_size;
            if (stream_total > expected_size) {
                return Status::kInvalid;
            }
            raw_budget += entry.raw_size;
            if (raw_budget > max_raw_symbols(expected_size)) {
                return Status::kInvalid;
            }
            if (entry.raw_size != 0) {
                if (entry.comp_size < frame_header) {
                    return Status::kInvalid;
                }
                if (entry.comp_size > payload.size() - frame_cursor) {
                    return Status::kTruncated;
                }
                frame_cursor += entry.comp_size;
            }
        }
        if (stream_total == 0) {
            // A flagged stream must carry at least one symbol.
            return Status::kInvalid;
        }
        stream_sizes[index] = stream_total;
    }
    if (frame_cursor != payload.size()) {
        return Status::kCorrupt;  // bytes after the last frame
    }
    if (max_memory_bytes != 0) {
        // Estimated peak of this block before anything large is allocated:
        // the token streams (one byte per raw symbol), the entropy arena (the
        // same symbols decoded once) and the output block. raw_budget already
        // passed the 4N bound above, so 2 * raw_budget + expected_size cannot
        // overflow.
        const std::uint64_t peak = 2 * raw_budget + expected_size;
        if (peak > max_memory_bytes) {
            // Same status as every other StreamLimits violation: there is no
            // separate "limit exceeded" status in the codec domain.
            return Status::kInvalid;
        }
    }
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if ((header.stream_mask & stream_bit(index)) != 0) {
            streams.data[index].reserve(static_cast<std::size_t>(stream_sizes[index]));
        }
    }

    // Second pass: parse every frame into one backend job. The frames are
    // decoded into a single arena (each at its own offset) and scattered back
    // into the streams afterwards, so a backend does one round trip per stage
    // instead of one per frame.
    ContextModel context_model;
    if (lit_ctx) {
        // The backend indexes `tables` by the presence bitmap: both must be
        // complete for this block.
        if (lit_model.tables.size() < context_count) {
            return Status::kInvalid;
        }
        context_model.ctx_bits = params.lit_ctx_bits;
        context_model.presence = std::span<const std::uint8_t>(
            lit_model.presence.data(), detail::lit_presence_size(params.lit_ctx_bits));
        context_model.tables =
            std::span<const rans::FrequencyTable>(lit_model.tables.data(), context_count);
    }

    FrameView frame;
    std::vector<DecodeFrameJob>& frame_jobs = ws.frame_jobs;
    std::vector<PendingFrame>& pending = ws.pending;
    frame_jobs.clear();
    pending.clear();
    frame_jobs.reserve(entry_count);
    pending.reserve(entry_count);
    std::uint64_t total_raw = 0;
    entry_index = 0;
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if ((header.stream_mask & stream_bit(index)) == 0) {
            continue;
        }
        for (std::uint32_t segment = 0; segment < header.num_segments; ++segment) {
            const SegmentEntry entry = directory[entry_index++];
            if (entry.raw_size == 0) {
                continue;  // comp_size is 0, checked in the first pass
            }
            if (entry.comp_size < frame_header) {
                return Status::kInvalid;
            }
            if (entry.comp_size > payload.size() - cursor) {
                return Status::kTruncated;
            }

            // read_frame reports the whole buffer as consumed on success;
            // check it anyway so a future rANS change cannot silently leave
            // bytes unread.
            std::size_t consumed = 0;
            const Status frame_status = from_rans_status(
                rans::read_frame(payload.subspan(cursor, entry.comp_size), lanes, frame, consumed));
            if (!ok(frame_status)) {
                return frame_status;
            }
            if (consumed != entry.comp_size) {
                return Status::kInvalid;
            }
            if (frame.raw_size != entry.raw_size) {
                return Status::kCorrupt;
            }
            if (entry.raw_size > std::numeric_limits<std::uint32_t>::max() - total_raw) {
                // The seam addresses the arena as out_offset + i with u32
                // fields: the frame must fit before its offset is assigned.
                return Status::kInvalid;
            }

            DecodeFrameJob job;
            job.table_index = static_cast<std::uint32_t>(index);
            job.context = (index == to_index(StreamIndex::kLit) && lit_ctx) ? &context_model
                                                                           : nullptr;
            job.raw_size = entry.raw_size;
            job.out_offset = static_cast<std::uint32_t>(total_raw);
            job.frame = payload.subspan(cursor, entry.comp_size);
            frame_jobs.push_back(job);
            pending.push_back(PendingFrame{index, segment, entry.raw_size, job.out_offset});
            total_raw += entry.raw_size;
            cursor += entry.comp_size;
        }
    }

    if (cursor != payload.size()) {
        return Status::kCorrupt;  // bytes after the last frame
    }

    std::vector<std::byte>& token_buffer = ws.token_buffer;
    token_buffer.resize(static_cast<std::size_t>(total_raw));
    if (!frame_jobs.empty()) {
        const DecodeJob job{lanes, std::span<const rans::FrequencyTable>(tables), frame_jobs,
                            total_raw};
        const DecodeOutcome outcome = decode_with_backend(entropy_backend, job, token_buffer);
        if (!ok(outcome.status)) {
            return outcome.status;
        }
    }
    for (const PendingFrame& item : pending) {
        std::vector<std::byte>& stream = streams.data[item.stream];
        stream.insert(stream.end(), token_buffer.begin() + item.out_offset,
                      token_buffer.begin() + item.out_offset + item.raw_size);
        streams.segment_sizes[item.stream][item.segment] = item.raw_size;
    }

    out.header = header;
    return Status::kOk;
}

// Rebuilds the block into a fixed output span. Never allocates: the caller
// already owns the exactly-sized buffer. Returns the same statuses as the
// vector version.
[[nodiscard]] Status reconstruct_into_impl(const TokenBlock& block, const CodecParams& params,
                                           std::span<std::byte> out) noexcept {
    const BlockHeader& header = block.header;
    const TokenStreams& streams = block.streams;
    const std::uint32_t expected_size = header.uncompressed_size;
    if (out.size() != expected_size) {
        return Status::kInvalid;
    }
    const bool rep = (header.flags & kHdrFlagRep) != 0;

    // LZ reconstruction with repeat distances; mirrors the parser's MTF rule.
    StreamReader lit(streams.view(StreamIndex::kLit));
    StreamReader ll(streams.view(StreamIndex::kLl));
    StreamReader ml(streams.view(StreamIndex::kMl));
    StreamReader d0(streams.view(StreamIndex::kD0));
    StreamReader d1(streams.view(StreamIndex::kD1));
    StreamReader d2(streams.view(StreamIndex::kD2));
    StreamReader rep_stream(streams.view(StreamIndex::kRep));
    StreamReader slot_stream(streams.view(StreamIndex::kSlot));

    const std::uint32_t window = params.window == 0 ? lz::kMaxWindow : params.window;
    std::array<std::uint32_t, 4> reps{1, 1, 1, 1};

    const auto read_distance = [](StreamReader& d0, StreamReader& d1, StreamReader& d2,
                                  std::uint32_t& distance) -> Status {
        std::uint8_t b0 = 0;
        std::uint8_t b1 = 0;
        std::uint8_t b2 = 0;
        StreamReader::Error error = d0.read_byte(b0);
        if (error != StreamReader::Error::kNone) {
            return Status::kCorrupt;
        }
        error = d1.read_byte(b1);
        if (error != StreamReader::Error::kNone) {
            return Status::kCorrupt;
        }
        error = d2.read_byte(b2);
        if (error != StreamReader::Error::kNone) {
            return Status::kCorrupt;
        }
        const std::uint32_t dcode =
            static_cast<std::uint32_t>(b0) | (static_cast<std::uint32_t>(b1) << 8) |
            (static_cast<std::uint32_t>(b2) << 16);
        distance = dcode + 1;  // never 0: 0xFFFFFF is 16 MiB
        return Status::kOk;
    };

    std::uint32_t position = 0;
    while (position < expected_size) {
        std::uint32_t literal_count = 0;
        StreamReader::Error error = ll.read_value(literal_count);
        if (error != StreamReader::Error::kNone) {
            return Status::kCorrupt;
        }
        if (static_cast<std::uint64_t>(position) + literal_count > expected_size) {
            return Status::kCorrupt;
        }
        std::span<const std::byte> literals;
        error = lit.read_bytes(literal_count, literals);
        if (error != StreamReader::Error::kNone) {
            return Status::kCorrupt;
        }
        std::copy(literals.begin(), literals.end(), out.begin() + position);
        position += literal_count;
        if (position == expected_size) {
            break;  // the trailing literal run (possibly empty) ended the block
        }

        std::uint32_t matchlen_code = 0;
        error = ml.read_value(matchlen_code);
        if (error != StreamReader::Error::kNone) {
            return Status::kCorrupt;
        }
        const std::uint64_t length64 = static_cast<std::uint64_t>(matchlen_code) + lz::kMinMatch;
        if (length64 > static_cast<std::uint64_t>(expected_size) - position) {
            return Status::kCorrupt;
        }
        const std::uint32_t length = static_cast<std::uint32_t>(length64);

        std::uint32_t distance = 0;
        if (rep) {
            std::uint8_t code = 0;
            error = rep_stream.read_byte(code);
            if (error != StreamReader::Error::kNone) {
                return Status::kCorrupt;
            }
            if (code < kRepCount) {
                distance = reps[code];
                const std::uint32_t chosen = reps[code];
                for (std::size_t slot = code; slot > 0; --slot) {
                    reps[slot] = reps[slot - 1];
                }
                reps[0] = chosen;
            } else if (code == 4) {
                const Status status = read_distance(d0, d1, d2, distance);
                if (!ok(status)) {
                    return status;
                }
                for (std::size_t slot = reps.size() - 1; slot > 0; --slot) {
                    reps[slot] = reps[slot - 1];
                }
                reps[0] = distance;
            } else {
                return Status::kCorrupt;
            }
        } else {
            const Status status = read_distance(d0, d1, d2, distance);
            if (!ok(status)) {
                return status;
            }
        }

        if (distance == 0 || distance > position) {
            return Status::kCorrupt;
        }
        if (distance > window) {
            return Status::kCorrupt;
        }

        lz::copy_match(out.data() + position, distance, length);
        position += length;
    }

    if (!lit.exhausted() || !ll.exhausted() || !ml.exhausted() || !d0.exhausted() || !d1.exhausted() ||
        !d2.exhausted() || !rep_stream.exhausted() || !slot_stream.exhausted()) {
        return Status::kCorrupt;
    }
    return Status::kOk;
}

// Vector wrapper around reconstruct_into_impl, kept for the Result path.
[[nodiscard]] Status reconstruct_impl(const TokenBlock& block, const CodecParams& params,
                                     std::vector<std::byte>& out) {
    out.assign(block.header.uncompressed_size, std::byte{0});
    return reconstruct_into_impl(block, params, out);
}

Status decode_impl(std::span<const std::byte> payload, std::uint32_t expected_size,
                   const CodecParams& params, std::uint32_t max_block_size,
                   Backend* entropy_backend, std::uint64_t max_memory_bytes,
                   std::vector<std::byte>& out) {
    TokenBlock block;
    const Status status = decode_token_streams_impl(payload, expected_size, params, max_block_size,
                                                    entropy_backend, block, max_memory_bytes);
    if (!ok(status)) {
        return status;
    }
    return reconstruct(block, params, out);
}

}  // namespace

Result compress(std::span<const std::byte> data, const Config& config) {
    return compress(data, config, nullptr);
}

Result compress(std::span<const std::byte> data, const Config& config,
                Backend* entropy_backend) {
    return compress(data, config, entropy_backend, nullptr);
}

Result compress(std::span<const std::byte> data, const Config& config,
                Backend* entropy_backend, ParseBackend* parse_backend) {
    try {
        return compress_impl(data, config, entropy_backend, parse_backend);
    } catch (const std::bad_alloc&) {
        return {Status::kOutOfMemory, {}};
    }
}

Result detail::compress_with_match_finder(std::span<const std::byte> data,
                                          const Config& config,
                                          MatchFinderParams match_finder) {
    try {
        return compress_impl(data, config, nullptr, nullptr, &match_finder);
    } catch (const std::bad_alloc&) {
        return {Status::kOutOfMemory, {}};
    }
}

CodecParams params_of(const Config& config) noexcept {
    CodecParams params;
    if (!ok(config.validate())) {
        // No silent narrowing: an invalid configuration maps to a parameter
        // block that decode_params() rejects (lanes 0 is never valid).
        params.lanes = 0;
        return params;
    }
    // Version 3 whenever a v3 feature is requested. v2 is written only for
    // sparse_tables = false && lit_ctx_bits <= 3 (docs/DGLZ2.md §3); the
    // default (sparse tables on) is v3, and a v2 decoder cannot read it.
    // kCodecParamsVersion is the maximum; checks go through
    // is_supported_params_version().
    const bool v3_feature = config.sparse_tables || config.lit_ctx_bits > kV2MaxLitCtxBits;
    params.version = v3_feature ? kCodecParamsVersion : kMinSupportedParamsVersion;
    params.lanes = static_cast<std::uint8_t>(config.lanes);  // validated 1..32
    params.flags = kFlagLz;
    if (config.rep) {
        params.flags = static_cast<std::uint8_t>(params.flags | kFlagRep);
    }
    if (config.lit_ctx_bits > 0) {
        params.flags = static_cast<std::uint8_t>(params.flags | kFlagLitCtx);
    }
    if (config.sparse_tables) {
        // The permission, not the per-block decision: a block may still be dense.
        params.flags = static_cast<std::uint8_t>(params.flags | kFlagSparseTables);
    }
    params.segment_shift = config.segment_shift;
    params.lit_ctx_bits = config.lit_ctx_bits;
    params.rep_count = config.rep ? kRepCount : std::uint8_t{0};
    // Informational: 1 when the strong (max/ultra) preset is selected.
    params.parse_mode = (config.max || config.ultra_match) ? std::uint8_t{1} : std::uint8_t{0};
    params.window = config.max_window == lz::kMaxWindow ? 0u : config.max_window;
    return params;
}

Result decompress(std::span<const std::byte> payload, std::uint32_t expected_size,
                  const CodecParams& params, std::uint32_t max_block_size) {
    return decompress(payload, expected_size, params, max_block_size, nullptr);
}

Result decompress(std::span<const std::byte> payload, std::uint32_t expected_size,
                  const CodecParams& params, std::uint32_t max_block_size,
                  Backend* entropy_backend) {
    try {
        std::vector<std::byte> out;
        const Status status = decode_impl(payload, expected_size, params, max_block_size,
                                          entropy_backend, process_decode_memory_limit(), out);
        if (!ok(status)) {
            return {status, {}};
        }
        return {Status::kOk, std::move(out)};
    } catch (const std::bad_alloc&) {
        return {Status::kOutOfMemory, {}};
    }
}

Status decode_token_streams(std::span<const std::byte> payload, std::uint32_t expected_size,
                            const CodecParams& params, TokenBlock& out, std::uint32_t max_block_size) {
    return decode_token_streams(payload, expected_size, params, out, max_block_size, nullptr);
}

Status decode_token_streams(std::span<const std::byte> payload, std::uint32_t expected_size,
                            const CodecParams& params, TokenBlock& out,
                            std::uint32_t max_block_size, Backend* entropy_backend) {
    try {
        return decode_token_streams_impl(payload, expected_size, params, max_block_size,
                                         entropy_backend, out, process_decode_memory_limit());
    } catch (const std::bad_alloc&) {
        return Status::kOutOfMemory;
    }
}

Status reconstruct(const TokenBlock& block, const CodecParams& params, std::vector<std::byte>& out) {
    try {
        return reconstruct_impl(block, params, out);
    } catch (const std::bad_alloc&) {
        return Status::kOutOfMemory;
    }
}

Result decompress(std::span<const std::byte> payload, std::uint32_t expected_size,
                  const Config& config) {
    return decompress(payload, expected_size, config, nullptr);
}

Result decompress(std::span<const std::byte> payload, std::uint32_t expected_size,
                  const Config& config, Backend* entropy_backend) {
    const Status config_status = config.validate();
    if (!ok(config_status)) {
        return {config_status, {}};
    }
    // The Config overload is driven by the whole configuration: its block
    // limit must be honoured, not silently replaced by a default argument.
    return decompress(payload, expected_size, params_of(config), config.max_block_size,
                      entropy_backend);
}

Status decompress_into(std::span<const std::byte> payload, std::span<std::byte> out,
                       const CodecParams& params, std::uint32_t max_block_size) noexcept {
    return decompress_into(payload, out, params, max_block_size, nullptr);
}

Status decompress_into(std::span<const std::byte> payload, std::span<std::byte> out,
                       const CodecParams& params, std::uint32_t max_block_size,
                       BlockBackend* block_backend) noexcept {
    if (out.size() > std::numeric_limits<std::uint32_t>::max()) {
        return Status::kInvalid;
    }
    if (block_backend != nullptr) {
        const BlockDecodeJob job{payload, static_cast<std::uint32_t>(out.size()), max_block_size,
                                 params, 0};
        std::array<Status, 1> statuses{Status::kInvalid};
        BackendError error = BackendError::kDeviceError;
        try {
            error = block_backend->decode(std::span<const BlockDecodeJob>(&job, 1), out,
                                          statuses);
        } catch (const std::bad_alloc&) {
            return Status::kOutOfMemory;
        } catch (...) {
            // The seam contract says decode() must not throw; a broken
            // implementation is a backend failure, not an escaping exception.
            error = BackendError::kDeviceError;
        }
        switch (error) {
            case BackendError::kOk:
                return statuses[0];
            case BackendError::kDeclined:
                break;  // no accelerator for this job: the CPU path below answers
            case BackendError::kOutOfMemory:
                return Status::kOutOfMemory;
            case BackendError::kDeviceError:
                return Status::kInvalid;
        }
    }
    try {
        // Entropy decoding still builds its token streams, but the block is
        // reconstructed straight into the caller's buffer: no full-size
        // intermediate output.
        TokenBlock block;
        const Status status =
            decode_token_streams_impl(payload, static_cast<std::uint32_t>(out.size()), params,
                                      max_block_size, nullptr, block,
                                      process_decode_memory_limit());
        if (!ok(status)) {
            return status;
        }
        return reconstruct_into_impl(block, params, out);
    } catch (const std::bad_alloc&) {
        return Status::kOutOfMemory;
    }
}

Status decompress_into(std::span<const std::byte> payload, std::span<std::byte> out,
                       const CodecParams& params, std::uint32_t max_block_size,
                       DecodeWorkspace& workspace) noexcept {
    if (out.size() > std::numeric_limits<std::uint32_t>::max()) {
        return Status::kInvalid;
    }
    try {
        // Same sequence as the plain path, but every scratch buffer of the
        // block (and of the entropy backend, which is per thread) survives
        // into the next call.
        const Status status =
            decode_token_streams_impl(payload, static_cast<std::uint32_t>(out.size()), params,
                                      max_block_size, nullptr, workspace.block,
                                      process_decode_memory_limit(), &workspace);
        if (!ok(status)) {
            return status;
        }
        return reconstruct_into_impl(workspace.block, params, out);
    } catch (const std::bad_alloc&) {
        return Status::kOutOfMemory;
    }
}

Status decompress_into_limited(std::span<const std::byte> payload, std::span<std::byte> out,
                               const CodecParams& params, std::uint32_t max_block_size,
                               std::uint64_t max_memory_bytes,
                               DecodeWorkspace* workspace) noexcept {
    if (out.size() > std::numeric_limits<std::uint32_t>::max()) {
        return Status::kInvalid;
    }
    try {
        // max_memory_bytes is passed as given: 0 disables the check, the
        // caller (the stream layer) has already resolved StreamLimits and the
        // process-wide default.
        DecodeWorkspace local;
        DecodeWorkspace& ws = workspace != nullptr ? *workspace : local;
        const Status status = decode_token_streams_impl(
            payload, static_cast<std::uint32_t>(out.size()), params, max_block_size, nullptr,
            ws.block, max_memory_bytes, &ws);
        if (!ok(status)) {
            return status;
        }
        return reconstruct_into_impl(ws.block, params, out);
    } catch (const std::bad_alloc&) {
        return Status::kOutOfMemory;
    }
}

Status compress_into(std::span<const std::byte> data, std::span<std::byte> out, std::size_t& written,
                     const Config& config) noexcept {
    try {
        // The block is compressed exactly once. If `out` is too small the
        // caller learns the required size through `written` and retries.
        const Result result = compress(data, config);
        if (!result.ok()) {
            return result.status;
        }
        written = result.bytes.size();
        if (written > out.size()) {
            return Status::kInvalid;  // caller retries with a larger buffer
        }
        std::copy(result.bytes.begin(), result.bytes.end(), out.begin());
        return Status::kOk;
    } catch (const std::bad_alloc&) {
        return Status::kOutOfMemory;
    }
}

}  // namespace digamma::codec::dglz2
