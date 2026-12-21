#include "digamma/codec/dglz2/dglz2.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "byte_io.hpp"
#include "digamma/codec/dglz2/backend.hpp"
#include "digamma/codec/detail/dglz2/match_finder.hpp"
#include "digamma/codec/detail/dglz2/parser.hpp"
#include "digamma/codec/detail/dglz2/streams.hpp"
#include "digamma/codec/detail/dglz2/token_block.hpp"
#include "digamma/codec/detail/lz/varint.hpp"
#include "digamma/codec/rans/codec.hpp"
#include "digamma/codec/detail/rans/model.hpp"
#include "digamma/codec/detail/rans/serialize.hpp"
#include "rans_ctx.hpp"

namespace digamma::codec::dglz2 {
namespace {

using rans::DecodeTable;
using rans::EncoderOutput;
using rans::FrameView;
using rans::FrequencyTable;

constexpr std::size_t kStreamCount = dglz2::kStreamCount;

// 256 frequencies of two bytes each.
constexpr std::size_t kTableBytes = rans::kSymbols * 2;

// One directory record per (stream, segment).
struct SegmentEntry {
    std::uint32_t raw_size = 0;
    std::uint32_t comp_size = 0;
};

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
    const std::unique_ptr<Backend> cpu = make_cpu_entropy_backend();
    const DecodeOutcome outcome = cpu->decode(job, out);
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
    const std::unique_ptr<Backend> cpu = make_cpu_entropy_backend();
    const EncodeOutcome outcome = cpu->encode(job, payload_out);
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
// Shared by the presence scan and the model builder so both agree exactly.
template <typename Function>
void for_each_lit_context(std::span<const std::byte> literals, std::span<const std::uint32_t> segment_sizes,
                          std::uint8_t ctx_bits, Function&& visit) {
    std::size_t offset = 0;
    for (const std::uint32_t raw : segment_sizes) {
        std::uint8_t previous = 0;
        for (std::uint32_t index = 0; index < raw; ++index) {
            const std::uint8_t value = byte_value(literals[offset + index]);
            const std::uint8_t context =
                ctx_bits == 0 ? std::uint8_t{0} : static_cast<std::uint8_t>(previous >> (8 - ctx_bits));
            visit(context, value);
            previous = value;
        }
        offset += raw;
    }
}

// Contexts that hold at least one literal.
[[nodiscard]] std::uint8_t lit_presence(std::span<const std::byte> literals,
                                       std::span<const std::uint32_t> segment_sizes,
                                       std::uint8_t ctx_bits) noexcept {
    std::array<std::uint64_t, kMaxContexts> totals{};
    for_each_lit_context(literals, segment_sizes, ctx_bits,
                         [&totals](std::uint8_t context, std::uint8_t) { ++totals[context]; });
    std::uint8_t presence = 0;
    for (std::size_t context = 0; context < kMaxContexts; ++context) {
        if (totals[context] != 0) {
            presence = static_cast<std::uint8_t>(presence | (1u << context));
        }
    }
    return presence;
}

// Builds the per-context LIT models. Each segment restarts the context chain
// (prev_literal = 0), exactly like the decoder.
[[nodiscard]] Status build_lit_model(const TokenStreams& streams, std::uint8_t ctx_bits,
                                     LitModel& out) noexcept {
    out = LitModel{};
    out.ctx_bits = ctx_bits;
    std::array<std::array<std::uint64_t, rans::kSymbols>, kMaxContexts> histogram{};
    std::array<std::uint64_t, kMaxContexts> totals{};

    for_each_lit_context(streams.view(StreamIndex::kLit), streams.segments(StreamIndex::kLit), ctx_bits,
                         [&histogram, &totals](std::uint8_t context, std::uint8_t value) {
                             ++histogram[context][value];
                             ++totals[context];
                         });

    const std::size_t context_count = std::size_t{1} << ctx_bits;
    for (std::size_t context = 0; context < context_count; ++context) {
        if (totals[context] == 0) {
            continue;
        }
        out.presence = static_cast<std::uint8_t>(out.presence | (1u << context));
        if (rans::normalize(histogram[context], totals[context], rans::kScale,
                            out.tables[context].freq) != rans::Status::kOk) {
            return Status::kInvalid;
        }
        rans::build_cum(out.tables[context].freq, out.tables[context].cum);
    }
    return Status::kOk;
}

[[nodiscard]] Status read_table(std::span<const std::byte> payload, std::size_t& cursor,
                                FrequencyTable& table, DecodeTable& lut) {
    if (payload.size() - cursor < kTableBytes) {
        return Status::kTruncated;
    }
    for (std::size_t symbol = 0; symbol < rans::kSymbols; ++symbol) {
        table.freq[symbol] = detail::load_u16_le(payload.data() + cursor + 2 * symbol);
    }
    cursor += kTableBytes;
    if (rans::total(table.freq) != rans::kScale) {
        return Status::kInvalid;
    }
    rans::build_cum(table.freq, table.cum);
    if (rans::build_lut(table, rans::kScale, lut) != rans::Status::kOk) {
        return Status::kInvalid;
    }
    return Status::kOk;
}

void append_table(const FrequencyTable& table, std::vector<std::byte>& out) {
    for (const std::uint16_t frequency : table.freq) {
        std::byte encoded[2];
        detail::store_u16_le(encoded, frequency);
        out.push_back(encoded[0]);
        out.push_back(encoded[1]);
    }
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
    std::uint64_t literals = 0;
    std::uint32_t matches = 0;
    std::uint32_t rep_matches = 0;
};

[[nodiscard]] BlockStats stats_of(const std::vector<Token>& tokens, std::uint32_t size) noexcept {
    BlockStats stats;
    stats.size = size;
    for (const Token& token : tokens) {
        if (token.kind == Token::Kind::kLiteralRun) {
            stats.literals += token.length;
        } else {
            ++stats.matches;
            if (token.rep_index >= 0) {
                ++stats.rep_matches;
            }
        }
    }
    return stats;
}

// Distributes the tokens over the eight streams. With `rep` false every match
// writes its distance bytes, whatever the parser recorded.
[[nodiscard]] Status build_streams(const std::vector<Token>& tokens, std::span<const std::byte> data,
                                   const Config& config, bool rep, TokenStreams& streams) {
    streams = TokenStreams{};
    streams.resize_segments(num_segments(static_cast<std::uint32_t>(data.size()), config.segment_shift));
    for (const Token& token : tokens) {
        const std::uint32_t segment = segment_of(token.position, config.segment_shift);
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
void collect_lit(const std::vector<Token>& tokens, std::span<const std::byte> data,
                 std::uint8_t segment_shift, std::uint32_t segments,
                 std::vector<std::byte>& literals, std::vector<std::uint32_t>& segment_sizes) {
    literals.clear();
    segment_sizes.assign(segments, 0);
    for (const Token& token : tokens) {
        if (token.kind != Token::Kind::kLiteralRun) {
            continue;
        }
        const std::uint32_t segment = segment_of(token.position, segment_shift);
        for (std::uint32_t offset = 0; offset < token.length; ++offset) {
            literals.push_back(data[token.position + offset]);
        }
        segment_sizes[segment] += token.length;
    }
}

// A repeated match may be as short as kMinMatch (3). If REP is not used in the
// packed block such a token gets no REP code, and a new-distance match of
// length 3 is not representable (docs/DGLZ2.md §5.1). Merges those bytes into
// the surrounding literal runs. Every kept match keeps exactly one preceding
// literal run (possibly empty), because the decoder expects one LL value per
// match.
[[nodiscard]] std::vector<Token> expand_short_matches(const std::vector<Token>& tokens) {
    std::vector<Token> out;
    std::uint32_t literal_start = 0;
    std::uint32_t literal_end = 0;
    for (const Token& token : tokens) {
        if (token.kind == Token::Kind::kLiteralRun || token.length < lz::kMinMatchEnc) {
            literal_end = std::max(literal_end, token.position + token.length);
            continue;
        }
        out.push_back(Token{Token::Kind::kLiteralRun, literal_start, literal_end - literal_start, 0, -1});
        out.push_back(token);
        literal_start = token.position + token.length;
        literal_end = literal_start;
    }
    if (literal_end > literal_start) {
        out.push_back(Token{Token::Kind::kLiteralRun, literal_start, literal_end - literal_start, 0, -1});
    }
    return out;
}

// Heuristic for blocks above kAutoTrialLimit.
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

[[nodiscard]] Features choose_features(const BlockStats& stats, std::uint8_t presence,
                                       const Config& config) noexcept {
    Features features;
    const bool rep_worthwhile =
        stats.matches > 0 &&
        ((stats.rep_matches >= kRepAmortiseMatches && 2ull * stats.rep_matches >= stats.matches) ||
         stats.rep_matches == stats.matches);
    features.rep = config.rep && rep_worthwhile;
    const std::size_t contexts = popcount(presence);
    // One context is exactly the unmodelled case (same table, plus a bitmap),
    // so contexts are only worth it from two up to six.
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
                                              std::uint8_t stream_mask,
                                              std::array<FrequencyTable, kStreamCount>& tables,
                                              LitModel& lit) {
    if (backend != nullptr) {
        LitTables lit_tables;
        const ModelJob job{std::span<const std::vector<std::byte>>(streams.data),
                           std::span<const std::uint32_t>(streams.segment_sizes[0]), ctx_bits,
                           lit_ctx};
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
            const Status status = build_lit_model(streams, ctx_bits, lit);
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

// Entropy-codes one block: tables (LIT per context when lit_ctx), directory and
// frames. The feature choice only affects this stage; the token streams come
// from the LZ parse.
[[nodiscard]] Status pack_block(const TokenStreams& streams, const BlockHeader& base, bool lit_ctx,
                                std::uint8_t ctx_bits, std::uint32_t lanes, Backend* entropy_backend,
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

    std::array<FrequencyTable, kStreamCount> tables{};
    LitModel lit_model;
    const ModelOutcome model_outcome = build_block_models(
        entropy_backend, streams, ctx_bits, lit_ctx, header.stream_mask, tables, lit_model);
    if (!ok(model_outcome.status)) {
        return model_outcome.status;
    }

    // Fixed prefix: header, optional LIT presence bitmap, frequency tables and
    // a zeroed directory that is patched once each frame is encoded.
    const std::vector<std::byte> header_bytes = encode_block_header(header);
    const std::size_t stream_count = popcount(header.stream_mask);
    const std::size_t entry_count = stream_count * static_cast<std::size_t>(segments);
    out.clear();
    out.reserve(header_bytes.size() + stream_count * kTableBytes + entry_count * 8);
    out.insert(out.end(), header_bytes.begin(), header_bytes.end());

    const std::size_t context_count = std::size_t{1} << ctx_bits;
    if (lit_ctx) {
        const std::size_t bitmap_bytes = (context_count + 7) / 8;
        std::vector<std::byte> bitmap(bitmap_bytes, std::byte{0});
        for (std::size_t context = 0; context < context_count; ++context) {
            if ((lit_model.presence & (1u << context)) != 0) {
                bitmap[context / 8] = static_cast<std::byte>(byte_value(bitmap[context / 8]) |
                                                            (1u << (context % 8)));
            }
        }
        out.insert(out.end(), bitmap.begin(), bitmap.end());
    }
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if ((header.stream_mask & stream_bit(index)) == 0) {
            continue;
        }
        if (index == 0 && lit_ctx) {
            for (std::size_t context = 0; context < context_count; ++context) {
                if ((lit_model.presence & (1u << context)) != 0) {
                    append_table(lit_model.tables[context], out);
                }
            }
        } else {
            append_table(tables[index], out);
        }
    }
    const std::size_t directory_offset = out.size();
    out.resize(directory_offset + entry_count * 8, std::byte{0});

    // One backend job for the whole block: every (stream, segment) slice is a
    // frame in a scratch payload (its slot is the worst case of the encoder),
    // and the actual bytes are appended in directory order afterwards.
    ContextModel context_model;
    if (lit_ctx) {
        context_model.ctx_bits = ctx_bits;
        context_model.presence = lit_model.presence;
        context_model.tables =
            std::span<const rans::FrequencyTable>(lit_model.tables.data(), context_count);
    }

    struct PendingEncode {
        std::uint32_t raw_size = 0;
        std::uint32_t slot = 0;
        std::size_t entry = 0;  // index of the directory record
    };
    std::vector<EncodeFrameJob> frame_jobs;
    std::vector<PendingEncode> pending;
    frame_jobs.reserve(entry_count);
    pending.reserve(entry_count);
    std::uint64_t slot_total = 0;
    std::uint64_t total_symbols = 0;
    std::size_t entry_index = 0;  // directory record of the current slice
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
                EncodeFrameJob job;
                job.table_index = static_cast<std::uint32_t>(index);
                job.context = (index == 0 && lit_ctx) ? &context_model : nullptr;
                job.symbols = slice;
                job.out_offset = static_cast<std::uint32_t>(slot_total);
                frame_jobs.push_back(job);
                pending.push_back(PendingEncode{raw_size, job.out_offset, entry_index});

                // Worst case of the encoder: header plus two payload bytes per symbol.
                slot_total += 4 + 8ull * lanes + 2ull * raw_size;
                total_symbols += raw_size;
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
    if (slot_total > std::numeric_limits<std::uint32_t>::max()) {
        return Status::kInvalid;  // the seam addresses slots with u32
    }
    std::vector<std::byte> scratch(static_cast<std::size_t>(slot_total));
    std::vector<std::uint32_t> written(pending.size(), 0);
    if (!frame_jobs.empty()) {
        const EncodeJob job{lanes, std::span<const rans::FrequencyTable>(tables), frame_jobs,
                            total_symbols, written};
        const EncodeOutcome outcome = encode_with_backend(entropy_backend, job, scratch);
        if (!ok(outcome.status)) {
            return outcome.status;
        }
    }

    // Assemble the frames in directory order. `record` is re-fetched after
    // every insert because it may reallocate `out`.
    for (std::size_t index = 0; index < pending.size(); ++index) {
        const PendingEncode& item = pending[index];
        const std::uint32_t frame_size = written[index];
        if (frame_size == 0) {
            return Status::kInvalid;
        }
        std::byte* record = out.data() + directory_offset + item.entry * 8;
        detail::store_u32_le(record, item.raw_size);
        detail::store_u32_le(record + 4, frame_size);
        out.insert(out.end(), scratch.begin() + item.slot,
                   scratch.begin() + item.slot + frame_size);
    }
    return Status::kOk;
}

// Runs the optional accelerated parse backend for one block; a backend that
// declines or fails is replaced by the CPU parser, which is also the default.
// The parse itself has no data errors on an already validated block, so any
// non-ok outcome simply falls back.
[[nodiscard]] std::vector<Token> parse_with_backend(ParseBackend* parse_backend,
                                                    std::span<const std::byte> data,
                                                    const ParseOptions& options) {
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
            (!tokens.empty() || data.empty())) {
            // An empty sequence for non-empty data cannot be a real parse: a
            // buggy backend falls back instead of producing a corrupt payload.
            return tokens;
        }
    }
    return parse(data, options);
}

Result compress_impl(std::span<const std::byte> data, const Config& config,
                     Backend* entropy_backend, ParseBackend* parse_backend) {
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

    ParseOptions parse_options;
    parse_options.match_finder = config.max ? kMaxParams : kFastParams;
    parse_options.max_window = config.max_window;
    parse_options.max_match = lz::kMaxMatchEnc;
    parse_options.rep = config.rep;
    parse_options.search_all_reps = config.max;

    const std::vector<Token> tokens = parse_with_backend(parse_backend, data, parse_options);
    const BlockStats stats = stats_of(tokens, static_cast<std::uint32_t>(data.size()));

    BlockHeader base;
    base.version = kFormatVersion;
    base.flags = kHdrFlagWindowBlock;
    base.uncompressed_size = static_cast<std::uint32_t>(data.size());
    base.segment_shift = config.segment_shift;
    base.num_segments = num_segments(static_cast<std::uint32_t>(data.size()), config.segment_shift);

    // Candidate feature sets: forced, an exact two-way trial for small blocks,
    // or the heuristic for large ones.
    std::vector<Features> candidates;
    if (!config.adaptive) {
        candidates.push_back({config.rep, config.lit_ctx_bits > 0});
    } else if (data.size() <= kAutoTrialLimit) {
        candidates.push_back({false, false});              // tried first: wins ties
        candidates.push_back({config.rep, config.lit_ctx_bits > 0});
    } else {
        // Context presence needs the literal order and the segment bounds
        // only, not a full token-stream build.
        std::vector<std::byte> literals;
        std::vector<std::uint32_t> lit_segments;
        collect_lit(tokens, data, config.segment_shift, base.num_segments, literals, lit_segments);
        const std::uint8_t presence =
            config.lit_ctx_bits > 0 ? lit_presence(literals, lit_segments, config.lit_ctx_bits) : 0;
        candidates.push_back(choose_features(stats, presence, config));
    }

    // A match of length 3 (only a repeated match can be that short) has no
    // representation once REP is dropped: expand it into literals.
    const std::vector<Token> expanded = expand_short_matches(tokens);
    const bool expansion_differs = expanded.size() != tokens.size();

    TokenStreams streams;
    std::vector<std::byte> best;
    std::vector<std::byte> packed;
    Features packed_features{};
    bool have_best = false;
    for (const Features& features : candidates) {
        if (have_best && features == packed_features) {
            continue;
        }
        const bool use_expanded = !features.rep && expansion_differs;
        const Status stream_status =
            build_streams(use_expanded ? expanded : tokens, data, config, features.rep, streams);
        if (!ok(stream_status)) {
            return {stream_status, {}};
        }
        const Status pack_status = pack_block(streams, base, features.lit_ctx,
                                              config.lit_ctx_bits, config.lanes,
                                              entropy_backend, packed);
        if (!ok(pack_status)) {
            return {pack_status, {}};
        }
        if (!have_best || packed.size() < best.size()) {
            best.swap(packed);
            have_best = true;
            packed_features = features;
        }
    }
    return {Status::kOk, std::move(best)};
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
                                 Backend* entropy_backend, TokenBlock& out) {
    if (params.version != kCodecParamsVersion) {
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

    // LIT context presence bitmap, then the context tables.
    LitModel lit_model;
    lit_model.ctx_bits = params.lit_ctx_bits;
    const std::size_t context_count = std::size_t{1} << params.lit_ctx_bits;
    if (lit_ctx) {
        const std::size_t bitmap_bytes = (context_count + 7) / 8;
        if (payload.size() - cursor < bitmap_bytes) {
            return Status::kTruncated;
        }
        std::uint8_t presence = 0;
        for (std::size_t context = 0; context < context_count; ++context) {
            const std::uint8_t value = byte_value(payload[cursor + context / 8]);
            if ((value & (1u << (context % 8))) != 0) {
                presence = static_cast<std::uint8_t>(presence | (1u << context));
            }
        }
        const std::uint8_t last = byte_value(payload[cursor + bitmap_bytes - 1]);
        if (context_count % 8 != 0 && (last >> (context_count % 8)) != 0) {
            return Status::kInvalid;  // reserved bits of the bitmap
        }
        cursor += bitmap_bytes;
        lit_model.presence = presence;
    }

    std::array<FrequencyTable, kStreamCount> tables{};
    std::array<DecodeTable, kStreamCount> luts{};
    for (std::size_t index = 0; index < kStreamCount; ++index) {
        if ((header.stream_mask & stream_bit(index)) == 0) {
            continue;
        }
        if (index == to_index(StreamIndex::kLit) && lit_ctx) {
            for (std::size_t context = 0; context < context_count; ++context) {
                if ((lit_model.presence & (1u << context)) == 0) {
                    continue;
                }
                const Status status =
                    read_table(payload, cursor, lit_model.tables[context], lit_model.luts[context]);
                if (!ok(status)) {
                    return status;
                }
            }
        } else {
            const Status status = read_table(payload, cursor, tables[index], luts[index]);
            if (!ok(status)) {
                return status;
            }
        }
    }

    const std::size_t entry_count = popcount(header.stream_mask) * static_cast<std::size_t>(header.num_segments);
    if (entry_count > (payload.size() - cursor) / 8) {
        return Status::kTruncated;
    }
    std::vector<SegmentEntry> directory(entry_count);
    for (SegmentEntry& entry : directory) {
        entry.raw_size = detail::load_u32_le(payload.data() + cursor);
        entry.comp_size = detail::load_u32_le(payload.data() + cursor + 4);
        cursor += 8;
    }

    TokenStreams streams;
    streams.resize_segments(header.num_segments);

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
    context_model.ctx_bits = params.lit_ctx_bits;
    context_model.presence = lit_model.presence;
    context_model.tables =
        std::span<const rans::FrequencyTable>(lit_model.tables.data(), context_count);

    struct PendingFrame {
        std::size_t stream = 0;
        std::uint32_t segment = 0;
        std::uint32_t raw_size = 0;
        std::uint32_t out_offset = 0;
    };
    FrameView frame;
    std::vector<DecodeFrameJob> frame_jobs;
    std::vector<PendingFrame> pending;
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
            if (total_raw > std::numeric_limits<std::uint32_t>::max()) {
                return Status::kInvalid;  // the seam addresses the arena with u32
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

    std::vector<std::byte> token_buffer(static_cast<std::size_t>(total_raw));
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
    out.streams = std::move(streams);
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

        if (distance >= length) {
            std::memcpy(out.data() + position, out.data() + position - distance, length);
        } else {
            // Overlapping copy. Seed one period from the preceding bytes, then
            // double the written region: the region is periodic with period
            // `distance`, so copying from its start is always correct and
            // costs O(log(length / distance)) memcpy calls instead of one per
            // byte.
            std::byte* const destination = out.data() + position;
            std::uint32_t written = std::min(distance, length);
            std::memcpy(destination, destination - distance, written);
            while (written < length) {
                const std::uint32_t chunk = std::min(written, length - written);
                std::memcpy(destination + written, destination, chunk);
                written += chunk;
            }
        }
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
                   Backend* entropy_backend, std::vector<std::byte>& out) {
    TokenBlock block;
    const Status status = decode_token_streams_impl(payload, expected_size, params, max_block_size,
                                                    entropy_backend, block);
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

CodecParams params_of(const Config& config) noexcept {
    CodecParams params;
    if (!ok(config.validate())) {
        // No silent narrowing: an invalid configuration maps to a parameter
        // block that decode_params() rejects (lanes 0 is never valid).
        params.lanes = 0;
        return params;
    }
    params.version = kCodecParamsVersion;
    params.lanes = static_cast<std::uint8_t>(config.lanes);  // validated 1..32
    params.flags = kFlagLz;
    if (config.rep) {
        params.flags = static_cast<std::uint8_t>(params.flags | kFlagRep);
    }
    if (config.lit_ctx_bits > 0) {
        params.flags = static_cast<std::uint8_t>(params.flags | kFlagLitCtx);
    }
    params.segment_shift = config.segment_shift;
    params.lit_ctx_bits = config.lit_ctx_bits;
    params.rep_count = config.rep ? kRepCount : std::uint8_t{0};
    params.parse_mode = config.max ? std::uint8_t{1} : std::uint8_t{0};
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
        const Status status =
            decode_impl(payload, expected_size, params, max_block_size, entropy_backend, out);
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
                                         entropy_backend, out);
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
                                      max_block_size, nullptr, block);
        if (!ok(status)) {
            return status;
        }
        return reconstruct_into_impl(block, params, out);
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
