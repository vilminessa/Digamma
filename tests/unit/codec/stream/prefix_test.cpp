// Differential tests of the internal prefix scanner: for real payloads it must
// report exactly the length the block decoder accepts, and every truncated
// prefix must ask for more bytes instead of reading past the end.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/detail/stream/block_prefix.hpp"
#include "stream_test_support.hpp"

namespace {

using namespace stream_test;
using digamma::codec::detail::stream::BlockPrefix;
using digamma::codec::detail::stream::PrefixStatus;
using digamma::codec::detail::stream::scan_dglz;
using digamma::codec::detail::stream::scan_dglz2;

constexpr std::uint32_t kMaxBlock = 16u << 20;

// Every strict prefix of a real payload is a valid but incomplete prefix.
template <typename Scan>
void require_every_prefix_incomplete(std::span<const std::byte> payload, const Scan& scan) {
    for (std::size_t cut = 0; cut < payload.size(); ++cut) {
        const BlockPrefix prefix = scan(payload.first(cut));
        REQUIRE_EQ(prefix.status, PrefixStatus::kNeedMore);
        REQUIRE(prefix.needed_total > cut);
    }
}

void check_payload_v1(std::span<const std::byte> data, const dglz::Config& config) {
    const dglz::Result compressed = dglz::compress(data, config);
    REQUIRE_EQ(compressed.status, Status::kOk);
    const dglz::CodecParams params = dglz::params_of(config);
    const std::span<const std::byte> payload = compressed.bytes;

    const BlockPrefix scan = scan_dglz(payload, params, kMaxBlock);
    REQUIRE_EQ(scan.status, PrefixStatus::kComplete);
    REQUIRE_EQ(scan.payload_size, static_cast<std::uint64_t>(payload.size()));
    REQUIRE_EQ(scan.uncompressed_size, static_cast<std::uint32_t>(data.size()));

    // The existing decoder accepts exactly this payload...
    const dglz::Result decoded = dglz::decompress(payload, static_cast<std::uint32_t>(data.size()), config);
    REQUIRE_EQ(decoded.status, Status::kOk);
    REQUIRE(decoded.bytes == std::vector<std::byte>(data.begin(), data.end()));
    // ... and rejects every strict prefix.
    for (const std::size_t cut : {payload.size() / 2, payload.size() - 1}) {
        REQUIRE(dglz::decompress(payload.first(cut), static_cast<std::uint32_t>(data.size()), config).status !=
                Status::kOk);
    }

    require_every_prefix_incomplete(payload, [&params](std::span<const std::byte> prefix) {
        return scan_dglz(prefix, params, kMaxBlock);
    });

    // Trailing bytes of the next block do not change the length.
    std::vector<std::byte> padded(payload.begin(), payload.end());
    padded.insert(padded.end(), 8, std::byte{0x5A});
    const BlockPrefix padded_scan = scan_dglz(padded, params, kMaxBlock);
    REQUIRE_EQ(padded_scan.status, PrefixStatus::kComplete);
    REQUIRE_EQ(padded_scan.payload_size, static_cast<std::uint64_t>(payload.size()));

    // Two concatenated payloads: the first length is found again.
    std::vector<std::byte> two(payload.begin(), payload.end());
    two.insert(two.end(), payload.begin(), payload.end());
    const BlockPrefix first_scan = scan_dglz(two, params, kMaxBlock);
    REQUIRE_EQ(first_scan.status, PrefixStatus::kComplete);
    REQUIRE_EQ(first_scan.payload_size, static_cast<std::uint64_t>(payload.size()));

    // A tighter block-size limit rejects the header.
    const BlockPrefix tight = scan_dglz(payload, params, static_cast<std::uint32_t>(data.size()) - 1);
    REQUIRE_EQ(tight.status, PrefixStatus::kInvalid);
}

void check_payload_v2(std::span<const std::byte> data, const dglz2::Config& config) {
    const dglz2::Result compressed = dglz2::compress(data, config);
    REQUIRE_EQ(compressed.status, Status::kOk);
    const dglz2::CodecParams params = dglz2::params_of(config);
    const std::span<const std::byte> payload = compressed.bytes;

    const BlockPrefix scan = scan_dglz2(payload, params, kMaxBlock);
    REQUIRE_EQ(scan.status, PrefixStatus::kComplete);
    REQUIRE_EQ(scan.payload_size, static_cast<std::uint64_t>(payload.size()));
    REQUIRE_EQ(scan.uncompressed_size, static_cast<std::uint32_t>(data.size()));

    const dglz2::Result decoded =
        dglz2::decompress(payload, static_cast<std::uint32_t>(data.size()), params);
    REQUIRE_EQ(decoded.status, Status::kOk);
    REQUIRE(decoded.bytes == std::vector<std::byte>(data.begin(), data.end()));
    for (const std::size_t cut : {payload.size() / 2, payload.size() - 1}) {
        REQUIRE(dglz2::decompress(payload.first(cut), static_cast<std::uint32_t>(data.size()), params).status !=
                Status::kOk);
    }

    require_every_prefix_incomplete(payload, [&params](std::span<const std::byte> prefix) {
        return scan_dglz2(prefix, params, kMaxBlock);
    });

    std::vector<std::byte> padded(payload.begin(), payload.end());
    padded.insert(padded.end(), 8, std::byte{0x5A});
    const BlockPrefix padded_scan = scan_dglz2(padded, params, kMaxBlock);
    REQUIRE_EQ(padded_scan.status, PrefixStatus::kComplete);
    REQUIRE_EQ(padded_scan.payload_size, static_cast<std::uint64_t>(payload.size()));

    const BlockPrefix tight = scan_dglz2(payload, params, static_cast<std::uint32_t>(data.size()) - 1);
    REQUIRE_EQ(tight.status, PrefixStatus::kInvalid);
}

std::vector<std::vector<std::byte>> corpora() {
    return {text_bytes(5000), random_bytes(5000, 11), mixed_bytes(4000, 4000),
            rep_bytes(6000), pattern_bytes(4000), text_bytes(1)};
}

}  // namespace

TEST(prefix_dglz_matches_the_decoder) {
    for (const std::vector<std::byte>& data : corpora()) {
        for (const bool max : {false, true}) {
            for (const std::uint32_t lanes : {1u, 8u, 32u}) {
                for (const std::uint8_t segment_shift : {std::uint8_t{0}, std::uint8_t{16}}) {
                    dglz::Config config;
                    config.max = max;
                    config.lanes = lanes;
                    config.segment_shift = segment_shift;
                    check_payload_v1(data, config);
                }
            }
        }
        // A tightened match window is part of the parameter block too.
        dglz::Config windowed;
        windowed.max_window = 1u << 16;
        check_payload_v1(data, windowed);
    }
}

TEST(prefix_dglz2_matches_the_decoder) {
    struct Variant {
        bool rep = true;
        std::uint8_t lit_ctx_bits = 3;
        bool adaptive = true;
        std::uint32_t lanes = 8;
    };
    const Variant variants[] = {
        Variant{},                                         // defaults
        Variant{true, 3, false, 8},                         // forced rep + lit ctx
        Variant{false, 0, false, 8},                        // neither feature
        Variant{true, 0, false, 4},                         // rep only
        Variant{false, 3, false, 4},                        // lit ctx only
        Variant{true, 1, false, 8},                         // fewer contexts
        Variant{true, 8, false, 8},                         // order-1: 32-byte bitmap
    };
    for (const std::vector<std::byte>& data : corpora()) {
        for (const Variant& variant : variants) {
            dglz2::Config config;
            config.rep = variant.rep;
            config.lit_ctx_bits = variant.lit_ctx_bits;
            config.adaptive = variant.adaptive;
            config.lanes = variant.lanes;
            check_payload_v2(data, config);
        }
        // Sparse frequency tables: the scanner parses them incrementally.
        dglz2::Config sparse;
        sparse.sparse_tables = true;
        sparse.adaptive = false;
        sparse.rep = true;
        sparse.lit_ctx_bits = 1;
        check_payload_v2(data, sparse);

        // Segment layouts and the max preset are encoded in the payload too.
        for (const std::uint8_t segment_shift : {std::uint8_t{0}, std::uint8_t{16}}) {
            dglz2::Config config;
            config.segment_shift = segment_shift;
            config.adaptive = false;
            check_payload_v2(data, config);
        }
        dglz2::Config max_config;
        max_config.max = true;
        check_payload_v2(data, max_config);
    }
}

TEST(prefix_rejects_bad_params) {
    const std::vector<std::byte> data = text_bytes(3000);
    const dglz::Result v1 = dglz::compress(data);
    REQUIRE_EQ(v1.status, Status::kOk);
    dglz2::Config forced;
    forced.adaptive = false;  // keep LIT contexts in the payload
    forced.lit_ctx_bits = dglz2::kV2MaxLitCtxBits;
    const dglz2::Result v2 = dglz2::compress(data, forced);
    REQUIRE_EQ(v2.status, Status::kOk);

    // A parameter block of a later format version is unsupported, a broken
    // one invalid.
    dglz::CodecParams bad_v1;
    bad_v1.version = 2;
    REQUIRE_EQ(scan_dglz(v1.bytes, bad_v1, kMaxBlock).status, PrefixStatus::kUnsupported);
    bad_v1.version = dglz::kCodecParamsVersion;
    bad_v1.lanes = 0;
    REQUIRE_EQ(scan_dglz(v1.bytes, bad_v1, kMaxBlock).status, PrefixStatus::kInvalid);

    // The LIT context count comes from the parameters: without LIT_CTX the
    // v2 payload cannot be scanned.
    dglz2::CodecParams no_lit_ctx = dglz2::params_of(dglz2::Config{});
    no_lit_ctx.flags = static_cast<std::uint8_t>(no_lit_ctx.flags & ~dglz2::kFlagLitCtx);
    REQUIRE_EQ(scan_dglz2(v2.bytes, no_lit_ctx, kMaxBlock).status, PrefixStatus::kInvalid);

    dglz2::CodecParams slot_mode = dglz2::params_of(dglz2::Config{});
    slot_mode.dist_mode = 1;
    REQUIRE_EQ(scan_dglz2(v2.bytes, slot_mode, kMaxBlock).status, PrefixStatus::kUnsupported);

    // An unknown parameter version is a feature of a later format, not
    // corruption (the same domain as decode_params()).
    dglz2::CodecParams bad_version = dglz2::params_of(dglz2::Config{});
    bad_version.version = 1;
    REQUIRE_EQ(scan_dglz2(v2.bytes, bad_version, kMaxBlock).status, PrefixStatus::kUnsupported);
}

TEST(prefix_error_branches) {
    using digamma::codec::dglz2::BlockHeader;
    using digamma::codec::lz::LzHeader;
    // DGLZ v1: TABLE_PER_SEGMENT is a later feature.
    LzHeader v1;
    v1.uncompressed_size = 100;
    v1.segment_shift = 16;
    v1.num_segments = digamma::codec::lz::num_segments(100, 16);
    v1.stream_mask = digamma::codec::lz::kAllStreamsMask;
    v1.table_per_segment = true;
    REQUIRE_EQ(scan_dglz(digamma::codec::lz::encode_header(v1), dglz::CodecParams{}, kMaxBlock).status,
               PrefixStatus::kUnsupported);

    BlockHeader v2;
    v2.uncompressed_size = 100;
    v2.segment_shift = 16;
    v2.num_segments = digamma::codec::dglz2::num_segments(100, 16);
    v2.stream_mask = 0x3F;

    // DGLZ2: TABLE_PER_SEGMENT...
    BlockHeader per_segment = v2;
    per_segment.flags = static_cast<std::uint8_t>(digamma::codec::dglz2::kHdrFlagWindowBlock |
                                                  digamma::codec::dglz2::kHdrFlagTablePerSegment);
    REQUIRE_EQ(scan_dglz2(digamma::codec::dglz2::encode_block_header(per_segment),
                          digamma::codec::dglz2::CodecParams{}, kMaxBlock)
                   .status,
               PrefixStatus::kUnsupported);
    // ... the reserved SLOT stream ...
    BlockHeader slot = v2;
    slot.flags = digamma::codec::dglz2::kHdrFlagWindowBlock;
    slot.stream_mask = static_cast<std::uint8_t>(1u << 7);
    REQUIRE_EQ(scan_dglz2(digamma::codec::dglz2::encode_block_header(slot),
                          digamma::codec::dglz2::CodecParams{}, kMaxBlock)
                   .status,
               PrefixStatus::kUnsupported);
    // ... a REP stream while REP is off ...
    BlockHeader rep = v2;
    rep.flags = digamma::codec::dglz2::kHdrFlagWindowBlock;
    rep.stream_mask = static_cast<std::uint8_t>(1u << 6);
    digamma::codec::dglz2::CodecParams no_rep = digamma::codec::dglz2::params_of(digamma::codec::dglz2::Config{});
    no_rep.flags = static_cast<std::uint8_t>(no_rep.flags & ~digamma::codec::dglz2::kFlagRep);
    REQUIRE_EQ(scan_dglz2(digamma::codec::dglz2::encode_block_header(rep), no_rep, kMaxBlock).status,
               PrefixStatus::kInvalid);
    // ... and reserved bits of the LIT presence bitmap.
    BlockHeader lit = v2;
    lit.flags = static_cast<std::uint8_t>(digamma::codec::dglz2::kHdrFlagWindowBlock |
                                          digamma::codec::dglz2::kHdrFlagLitCtx);
    lit.stream_mask = 1;  // LIT only
    std::vector<std::byte> bitmap_payload = digamma::codec::dglz2::encode_block_header(lit);
    bitmap_payload.push_back(std::byte{0x04});  // context 2 is reserved for lit_ctx_bits = 1
    digamma::codec::dglz2::CodecParams one_bit = digamma::codec::dglz2::params_of(digamma::codec::dglz2::Config{});
    one_bit.lit_ctx_bits = 1;
    REQUIRE_EQ(scan_dglz2(bitmap_payload, one_bit, kMaxBlock).status, PrefixStatus::kInvalid);
}

TEST(prefix_never_reads_past_the_end) {
    // Arbitrary prefixes of an arbitrary byte soup: the scanner may reject
    // them, but it must never ask for less than it has already seen (which
    // would make a stream loop forever) and must stay inside the span.
    //
    // Note: in a normal build only the needed_total <= cut property is
    // observable; the span bound itself is only enforced by an ASan build
    // (which reports a real overread as a container overflow).
    const std::vector<std::byte> soup = random_bytes(300, 5);
    for (std::size_t cut = 0; cut <= soup.size(); ++cut) {
        const std::span<const std::byte> prefix(soup.data(), cut);
        const BlockPrefix results[] = {
            scan_dglz(prefix, dglz::CodecParams{}, kMaxBlock),
            scan_dglz2(prefix, dglz2::params_of(dglz2::Config{}), kMaxBlock),
        };
        for (const BlockPrefix& result : results) {
            if (result.status == PrefixStatus::kNeedMore) {
                REQUIRE(result.needed_total > cut);
            }
        }
    }
}
