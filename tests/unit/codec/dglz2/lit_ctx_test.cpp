// LIT context tests: the presence bitmap, sparse tables, the per-segment
// context reset and the "selected context without a table" rule.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "dglz2_test_support.hpp"
#include "digamma/codec/detail/rans/model.hpp"
#include "digamma/codec/rans/common.hpp"
#include "rans_ctx.hpp"

namespace {

using dglz2_test::compress_ok;
using dglz2_test::Config;
using dglz2_test::decompress;
using dglz2_test::decompress_ok;
using dglz2_test::layout_of;
using dglz2_test::params_of;
using dglz2_test::popcount;
using dglz2_test::Status;
using dglz2_test::text_bytes;

constexpr std::uint8_t kLitCtxHeaderFlag = 0x04;

std::vector<std::size_t> present_contexts(std::span<const std::uint8_t> presence,
                                          std::size_t context_count) {
    std::vector<std::size_t> contexts;
    for (std::size_t context = 0; context < context_count; ++context) {
        if (((presence[context / 8] >> (context % 8)) & 1u) != 0) {
            contexts.push_back(context);
        }
    }
    return contexts;
}

}  // namespace

TEST(lit_contexts_are_sparse_and_roundtrip) {
    const std::vector<std::byte> data = text_bytes(20000);
    Config config;
    config.adaptive = false;
    config.lit_ctx_bits = 3;  // v2-style context model for this layout check
    const std::vector<std::byte> payload = compress_ok(data, config);
    const auto layout = layout_of(payload);
    REQUIRE((layout.header_flags & kLitCtxHeaderFlag) != 0);
    REQUIRE(dglz2_test::presence_count(layout.presence) > 1);  // a real context model
    REQUIRE(layout.bitmap_bytes == 1);       // lit_ctx_bits = 3
    REQUIRE(decompress_ok(payload, static_cast<std::uint32_t>(data.size()), params_of(config)) == data);
}

TEST(lit_rans_hand_computed_vector) {
    // One context, two equiprobable symbols, M = 2, L = 2. The expected state
    // is computed by hand from x = floor(x / freq) * M + (x % freq) + cum:
    // start x = L = 2; 'b' (cum 1): x = 2*2 + 0 + 1 = 5; 'a' (cum 0): x = 5*2 + 0 + 0 = 10.
    using digamma::codec::dglz2::decode_lit;
    using digamma::codec::dglz2::encode_lit;
    using digamma::codec::dglz2::LitModel;
    using digamma::codec::rans::CoderParams;
    using digamma::codec::rans::EncoderOutput;

    CoderParams params;
    params.scale_bits = 1;
    params.scale = 2;
    params.lower_bound = 2;
    REQUIRE(params.valid());

    LitModel model;
    model.ctx_bits = 0;
    model.presence[0] = 1;
    model.tables.resize(1);
    model.luts.resize(1);
    model.tables[0].freq[static_cast<std::size_t>('a')] = 1;
    model.tables[0].freq[static_cast<std::size_t>('b')] = 1;
    digamma::codec::rans::build_cum(model.tables[0].freq, model.tables[0].cum);
    REQUIRE_EQ(digamma::codec::rans::build_lut(model.tables[0], params.scale, model.luts[0]),
               digamma::codec::rans::Status::kOk);

    const std::array<std::byte, 2> symbols{std::byte{'a'}, std::byte{'b'}};
    std::vector<digamma::codec::rans::EncodeModel> encode_models(1);
    REQUIRE_EQ(digamma::codec::rans::build_encode_model(model.tables[0], params, encode_models[0]),
               digamma::codec::rans::Status::kOk);
    EncoderOutput encoded;
    REQUIRE_EQ(encode_lit(symbols, model, encode_models, params, 1, encoded), Status::kOk);
    REQUIRE_EQ(encoded.state.size(), std::size_t{1});
    REQUIRE_EQ(encoded.state[0], std::uint32_t{10});
    REQUIRE(encoded.regions[0].empty());

    const std::array<std::uint32_t, 1> lane_len{0};
    std::vector<std::byte> decoded;
    REQUIRE_EQ(decode_lit(encoded.state, lane_len, {}, 2, 2, model, params, 1, decoded), Status::kOk);
    REQUIRE_EQ(decoded.size(), std::size_t{2});
    REQUIRE_EQ(decoded[0], std::byte{'a'});
    REQUIRE_EQ(decoded[1], std::byte{'b'});
}

TEST(lit_rans_hand_computed_renormalisation) {
    // Ten 'b's with M = 2, L = 2 and two equiprobable symbols. Each 'b' adds
    // one to the state (x -> 2x + 1), so from x = 2 the state reaches 383;
    // at 383 >= 256 * freq one renormalisation byte (0x7F) is emitted and
    // x = 1 before the transition: final state 15, one payload byte. Decoding
    // 15 -> 7 -> 3 -> 1 forces the byte back in (x = 0x17F), then
    // 383 -> 191 -> ... -> 2, ending exactly at L after ten symbols.
    using digamma::codec::dglz2::decode_lit;
    using digamma::codec::dglz2::encode_lit;
    using digamma::codec::dglz2::LitModel;
    using digamma::codec::rans::CoderParams;
    using digamma::codec::rans::EncoderOutput;

    CoderParams params;
    params.scale_bits = 1;
    params.scale = 2;
    params.lower_bound = 2;
    REQUIRE(params.valid());

    LitModel model;
    model.ctx_bits = 0;
    model.presence[0] = 1;
    model.tables.resize(1);
    model.luts.resize(1);
    model.tables[0].freq[static_cast<std::size_t>('a')] = 1;
    model.tables[0].freq[static_cast<std::size_t>('b')] = 1;
    digamma::codec::rans::build_cum(model.tables[0].freq, model.tables[0].cum);
    REQUIRE_EQ(digamma::codec::rans::build_lut(model.tables[0], params.scale, model.luts[0]),
               digamma::codec::rans::Status::kOk);

    const std::vector<std::byte> symbols(10, std::byte{'b'});
    std::vector<digamma::codec::rans::EncodeModel> encode_models(1);
    REQUIRE_EQ(digamma::codec::rans::build_encode_model(model.tables[0], params, encode_models[0]),
               digamma::codec::rans::Status::kOk);
    EncoderOutput encoded;
    REQUIRE_EQ(encode_lit(symbols, model, encode_models, params, 1, encoded), Status::kOk);
    REQUIRE_EQ(encoded.state.size(), std::size_t{1});
    REQUIRE_EQ(encoded.state[0], std::uint32_t{15});
    REQUIRE_EQ(encoded.regions[0], std::vector<std::byte>{std::byte{0x7F}});

    // Decode the hand-written golden frame, not the encoder output.
    const std::array<std::uint32_t, 1> state{15};
    const std::array<std::uint32_t, 1> lane_len{1};
    const std::array<std::byte, 1> payload{std::byte{0x7F}};
    std::vector<std::byte> decoded;
    REQUIRE_EQ(decode_lit(state, lane_len, payload, 10, 10, model, params, 1, decoded), Status::kOk);
    REQUIRE(decoded == symbols);
}

TEST(lit_order1_presence_is_a_full_bitmap) {
    // k = 8: the presence bitmap is exactly 32 bytes and the block round-trips.
    const std::vector<std::byte> data = text_bytes(20000);
    Config config;
    config.adaptive = false;
    config.lit_ctx_bits = 8;
    const std::vector<std::byte> payload = compress_ok(data, config);
    const auto layout = layout_of(payload, 8);
    REQUIRE((layout.header_flags & kLitCtxHeaderFlag) != 0);
    REQUIRE_EQ(layout.bitmap_bytes, std::size_t{32});
    // Context 0 (the order-0 escape table) is always present; which further
    // contexts pay off is the benefit rule's decision.
    REQUIRE((layout.presence[0] & 0x01u) != 0);
    REQUIRE(decompress_ok(payload, static_cast<std::uint32_t>(data.size()), params_of(config)) == data);
}

TEST(lit_order1_roundtrip_all_contexts) {
    // Random literals touch (nearly) every one of the 256 contexts.
    const std::vector<std::byte> data = dglz2_test::random_bytes(128 * 1024, 9);
    Config config;
    config.adaptive = false;
    config.lit_ctx_bits = 8;
    const std::vector<std::byte> payload = compress_ok(data, config);
    REQUIRE(decompress_ok(payload, static_cast<std::uint32_t>(data.size()), params_of(config)) == data);
}

TEST(lit_order1_single_context_roundtrip) {
    // One repeated byte: the context chain never leaves 0x61, so only context
    // 0x61 holds symbols. Context 0 (the escape target) is still present.
    const std::vector<std::byte> data(10000, std::byte{0x61});
    Config config;
    config.adaptive = false;
    config.lit_ctx_bits = 8;
    const std::vector<std::byte> payload = compress_ok(data, config);
    const auto layout = layout_of(payload, 8);
    REQUIRE((layout.presence[0] & 1u) != 0);  // context 0 always has a table
    REQUIRE(decompress_ok(payload, static_cast<std::uint32_t>(data.size()), params_of(config)) == data);
}

TEST(lit_order1_segment_reset) {
    // Several 64 KiB segments: the context chain restarts at every segment in
    // the encoder and the decoder alike.
    const std::vector<std::byte> data = dglz2_test::prose_bytes(200000);
    Config config;
    config.adaptive = false;
    config.lit_ctx_bits = 8;
    config.segment_shift = 16;
    const std::vector<std::byte> payload = compress_ok(data, config);
    REQUIRE(decompress_ok(payload, static_cast<std::uint32_t>(data.size()), params_of(config)) == data);
}

TEST(lit_order1_fallback_to_context_zero) {
    // A compact (k = 8) frame whose second symbol selects a context without a
    // table: it escapes to context 0 instead of failing.
    using digamma::codec::dglz2::decode_lit;
    using digamma::codec::dglz2::LitModel;
    using digamma::codec::rans::CoderParams;

    CoderParams params;
    params.scale_bits = 1;
    params.scale = 2;
    params.lower_bound = 2;
    REQUIRE(params.valid());

    LitModel model;
    model.ctx_bits = 8;
    model.presence[0] = 1;  // only context 0
    model.tables.resize(256);
    model.tables[0].freq[static_cast<std::size_t>('a')] = 1;
    model.tables[0].freq[static_cast<std::size_t>('b')] = 1;
    digamma::codec::rans::build_cum(model.tables[0].freq, model.tables[0].cum);
    model.cum.assign(256 * 256, 0);
    model.coarse.assign(256 * 1024, 0);
    REQUIRE_EQ(digamma::codec::dglz2::detail::lit_build_cum(model.tables[0].freq.data(),
                                                            model.cum.data()),
               std::uint32_t{2});
    digamma::codec::dglz2::detail::lit_build_coarse(model.cum.data(), model.coarse.data());

    // Hand-written frame "ab": state 10 with no payload (see the k = 0 vector).
    // The second symbol's context is 'a' = 97, which has no table.
    const std::array<std::uint32_t, 1> state{10};
    const std::array<std::uint32_t, 1> lane_len{0};
    std::vector<std::byte> decoded;
    REQUIRE_EQ(decode_lit(state, lane_len, {}, 2, 2, model, params, 1, decoded), Status::kOk);
    REQUIRE_EQ(decoded.size(), std::size_t{2});
    REQUIRE_EQ(decoded[0], std::byte{'a'});
    REQUIRE_EQ(decoded[1], std::byte{'b'});

    // Without the escape table the frame is corrupt.
    model.presence.fill(0);
    REQUIRE_EQ(decode_lit(state, lane_len, {}, 2, 2, model, params, 1, decoded), Status::kCorrupt);
}

TEST(lit_select_contexts_keeps_the_escape_and_drops_noise) {
    // The deterministic selection of the encoder (k >= 4): context 0 always
    // stays, a well-supported context is kept, a one-symbol context is not.
    using digamma::codec::dglz2::detail::lit_select_contexts;
    std::vector<std::array<std::uint64_t, 256>> histograms(16);
    std::vector<std::uint64_t> totals(16, 0);
    histograms[0][0] = 500;  // order-0 fallback: one bit per symbol
    histograms[0][1] = 500;
    totals[0] = 1000;
    histograms[1][1] = 100000;  // very predictable and frequent: worth a table
    totals[1] = 100000;
    histograms[2][2] = 1;  // one symbol: the table would cost more than it saves
    totals[2] = 1;

    std::array<std::uint8_t, 32> presence{};
    lit_select_contexts(histograms, totals, 4, true, presence);
    REQUIRE((presence[0] & 0x01u) != 0);  // context 0
    REQUIRE((presence[0] & 0x02u) != 0);  // context 1
    REQUIRE((presence[0] & 0x04u) == 0);  // context 2
}

TEST(lit_contexts_disabled) {
    const std::vector<std::byte> data = text_bytes(20000);
    Config config;
    config.lit_ctx_bits = 0;
    const std::vector<std::byte> payload = compress_ok(data, config);
    const auto layout = layout_of(payload, 0);
    REQUIRE((layout.header_flags & kLitCtxHeaderFlag) == 0);
    REQUIRE(decompress_ok(payload, static_cast<std::uint32_t>(data.size()), params_of(config)) == data);
}

TEST(lit_context_selected_without_table_is_corrupt) {
    const std::vector<std::byte> data = text_bytes(20000);
    Config config;
    config.adaptive = false;
    config.lit_ctx_bits = 3;       // v2-style layout for this table-erasure test
    config.sparse_tables = false;  // the test erases one fixed 512-byte table
    const auto params = params_of(config);
    const std::vector<std::byte> original = compress_ok(data, config);
    const auto layout = layout_of(original);
    const std::vector<std::size_t> contexts = present_contexts(layout.presence, 8);
    REQUIRE(contexts.size() >= 2);

    // Remove the table of the second context and clear its presence bit: the
    // remaining tables stay aligned because exactly its 512 bytes are gone.
    const std::size_t victim = contexts[1];
    std::size_t table_offset = layout.tables_offset;
    for (const std::size_t context : contexts) {
        if (context == victim) {
            break;
        }
        table_offset += 512;
    }
    std::vector<std::byte> payload = original;
    payload.erase(payload.begin() + static_cast<std::ptrdiff_t>(table_offset),
                  payload.begin() + static_cast<std::ptrdiff_t>(table_offset + 512));
    payload[layout.bitmap_offset] = static_cast<std::byte>(
        std::to_integer<std::uint8_t>(payload[layout.bitmap_offset]) & ~(1u << victim) & 0xFFu);

    REQUIRE_EQ(decompress(payload, static_cast<std::uint32_t>(data.size()), params).status, Status::kCorrupt);
}

TEST(lit_context_bitmap_reserved_bits) {
    const std::vector<std::byte> data = text_bytes(20000);
    Config config;
    config.lit_ctx_bits = 1;  // 2 contexts: 6 reserved bits in the bitmap byte
    config.adaptive = false;
    const auto params = params_of(config);
    std::vector<std::byte> payload = compress_ok(data, config);
    const auto layout = layout_of(payload, 1);
    payload[layout.bitmap_offset] = static_cast<std::byte>(
        std::to_integer<std::uint8_t>(payload[layout.bitmap_offset]) | 0x80u);
    REQUIRE_EQ(decompress(payload, static_cast<std::uint32_t>(data.size()), params).status, Status::kInvalid);
}

TEST(lit_context_requires_params_flag) {
    const std::vector<std::byte> data = text_bytes(20000);
    Config config;
    config.adaptive = false;
    auto params = params_of(config);
    params.flags = static_cast<std::uint8_t>(params.flags & ~0x04u);  // clear LIT_CTX
    const std::vector<std::byte> payload = compress_ok(data, config);
    REQUIRE_EQ(decompress(payload, static_cast<std::uint32_t>(data.size()), params).status, Status::kInvalid);
}
