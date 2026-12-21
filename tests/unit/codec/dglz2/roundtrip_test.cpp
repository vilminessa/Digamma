// DGLZ2 round trips: compress -> decompress on every corpus, fast and max,
// segment_shift 0 and 16, lane counts, determinism and the empty-input rule.

#include <cstddef>
#include <cstdint>
#include <vector>

#include "dglz2_test_support.hpp"
#include "digamma/codec/detail/dglz2/streams.hpp"

namespace {

using dglz2_test::bytes_from;
using dglz2_test::compress;
using dglz2_test::compress_ok;
using dglz2_test::Config;
using dglz2_test::Corpus;
using dglz2_test::decompress;
using dglz2_test::decompress_ok;
using dglz2_test::params_of;
using dglz2_test::Status;
using dglz2_test::text_bytes;

const std::vector<Corpus>& all_corpora() {
    static const std::vector<Corpus> data = dglz2_test::corpora();
    return data;
}

void roundtrip(const std::vector<std::byte>& data, const Config& config) {
    const auto params = params_of(config);
    const std::vector<std::byte> payload = compress_ok(data, config);
    REQUIRE(!payload.empty());
    const std::vector<std::byte> decoded =
        decompress_ok(payload, static_cast<std::uint32_t>(data.size()), params);
    REQUIRE_EQ(decoded.size(), data.size());
    REQUIRE(decoded == data);
}

}  // namespace

TEST(roundtrip_corpora_fast) {
    Config config;
    REQUIRE(!config.max);
    for (const Corpus& corpus : all_corpora()) {
        roundtrip(corpus.data, config);
    }
}

TEST(roundtrip_corpora_max) {
    Config config;
    config.max = true;
    for (const Corpus& corpus : all_corpora()) {
        roundtrip(corpus.data, config);
    }
}

TEST(roundtrip_without_rep_or_contexts) {
    const std::vector<std::byte> data = dglz2_test::mixed_bytes();
    for (const bool use_max : {false, true}) {
        for (const bool rep : {false, true}) {
            for (const std::uint8_t ctx : {std::uint8_t{0}, std::uint8_t{1}, std::uint8_t{2},
                                           std::uint8_t{3}}) {
                Config config;
                config.max = use_max;
                config.rep = rep;
                config.lit_ctx_bits = ctx;
                config.adaptive = false;  // really force the combination
                roundtrip(data, config);
            }
        }
    }
}

TEST(roundtrip_single_segment_mode) {
    const std::vector<std::byte> data = text_bytes(70000);
    for (const bool use_max : {false, true}) {
        for (const bool adaptive : {false, true}) {
            Config config;
            config.max = use_max;
            config.segment_shift = 0;
            config.adaptive = adaptive;
            roundtrip(data, config);
        }
    }
}

TEST(roundtrip_multi_segment) {
    const std::vector<std::byte> data = dglz2_test::mixed_bytes();
    REQUIRE(data.size() > 3 * 64 * 1024);
    for (const bool use_max : {false, true}) {
        Config config;
        config.max = use_max;
        config.segment_shift = 16;
        roundtrip(data, config);
    }
}

TEST(roundtrip_lanes) {
    const std::vector<std::byte> data = text_bytes(20000);
    for (const std::uint32_t lanes : {1u, 2u, 3u, 4u, 5u, 7u, 8u, 9u, 16u, 31u, 32u}) {
        Config config;
        config.lanes = lanes;
        roundtrip(data, config);
    }
}

TEST(compress_is_deterministic) {
    for (const bool use_max : {false, true}) {
        Config config;
        config.max = use_max;
        for (const std::vector<std::byte>& data :
             {text_bytes(9000), dglz2_test::mixed_bytes(), dglz2_test::random_bytes(20000, 7)}) {
            const std::vector<std::byte> first = compress_ok(data, config);
            const std::vector<std::byte> second = compress_ok(data, config);
            REQUIRE(first == second);
        }
    }
}

TEST(header_matches_the_input) {
    const std::vector<std::byte> data = dglz2_test::mixed_bytes();
    const Config config;
    const std::vector<std::byte> payload = compress_ok(data, config);
    const auto header = digamma::codec::dglz2::decode_block_header(payload);
    REQUIRE(header.has_value());
    REQUIRE_EQ(header->version, std::uint8_t{2});
    REQUIRE_EQ(header->uncompressed_size, static_cast<std::uint32_t>(data.size()));
    REQUIRE_EQ(header->segment_shift, std::uint8_t{16});
    REQUIRE((header->flags & digamma::codec::dglz2::kHdrFlagTablePerSegment) == 0);
    REQUIRE(header->stream_mask != 0);
}

TEST(empty_input_is_rejected) {
    const Config config;
    const auto result = compress({}, config);
    REQUIRE_EQ(result.status, Status::kInvalid);
    REQUIRE(result.bytes.empty());
}

TEST(config_validate_matrix) {
    Config config;
    REQUIRE_EQ(config.validate(), Status::kOk);

    config = Config{};
    config.lanes = 0;
    REQUIRE_EQ(config.validate(), Status::kInvalid);
    config.lanes = 33;
    REQUIRE_EQ(config.validate(), Status::kInvalid);
    config.lanes = 32;
    REQUIRE_EQ(config.validate(), Status::kOk);

    config = Config{};
    config.segment_shift = 8;
    REQUIRE_EQ(config.validate(), Status::kInvalid);
    config.segment_shift = 0;
    REQUIRE_EQ(config.validate(), Status::kOk);

    config = Config{};
    config.max_window = 0;
    REQUIRE_EQ(config.validate(), Status::kInvalid);
    config.max_window = digamma::codec::lz::kMaxWindow + 1;
    REQUIRE_EQ(config.validate(), Status::kInvalid);

    config = Config{};
    config.lit_ctx_bits = 4;
    REQUIRE_EQ(config.validate(), Status::kInvalid);
    config.lit_ctx_bits = 3;
    REQUIRE_EQ(config.validate(), Status::kOk);

    config = Config{};
    config.max_block_size = 0;
    REQUIRE_EQ(config.validate(), Status::kInvalid);

    // params_of never narrows silently: an invalid config yields invalid params.
    Config invalid;
    invalid.lanes = 1000;
    const auto params = params_of(invalid);
    REQUIRE_EQ(params.lanes, std::uint8_t{0});
    digamma::codec::dglz2::CodecParams parsed;
    REQUIRE_EQ(digamma::codec::dglz2::decode_params(digamma::codec::dglz2::encode_params(params), parsed),
               Status::kInvalid);
}

TEST(compress_rejects_bad_config) {
    const std::vector<std::byte> data = bytes_from("abcabcabcabc");
    Config config;
    config.lanes = 0;
    REQUIRE_EQ(compress(data, config).status, Status::kInvalid);
    config = Config{};
    config.segment_shift = 8;
    REQUIRE_EQ(compress(data, config).status, Status::kInvalid);
    config = Config{};
    config.max_window = 0;
    REQUIRE_EQ(compress(data, config).status, Status::kInvalid);
    config = Config{};
    config.lit_ctx_bits = 4;
    REQUIRE_EQ(compress(data, config).status, Status::kInvalid);
    config = Config{};
    config.max_block_size = 4;
    REQUIRE_EQ(compress(data, config).status, Status::kInvalid);
}

TEST(decompress_rejects_expected_size_out_of_range) {
    const std::vector<std::byte> data = bytes_from("abcabcabcabc");
    const Config config;
    const auto params = params_of(config);
    const std::vector<std::byte> payload = compress_ok(data, config);
    const std::uint32_t size = static_cast<std::uint32_t>(data.size());
    REQUIRE_EQ(decompress(payload, size + 1, params).status, Status::kInvalid);
    REQUIRE_EQ(decompress(payload, size - 1, params).status, Status::kInvalid);
    REQUIRE_EQ(decompress(payload, 0, params).status, Status::kInvalid);
    REQUIRE_EQ(decompress(payload, size, params, 4).status, Status::kInvalid);
}
