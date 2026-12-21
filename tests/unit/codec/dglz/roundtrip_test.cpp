// DGLZ round trips: compress -> decompress on every corpus, fast and max, plus
// determinism and the LZ header bookkeeping of the payload.

#include <cstddef>
#include <cstdint>
#include <vector>

#include "dglz_test_support.hpp"
#include "digamma/codec/dglz/dglz.hpp"
#include "digamma/codec/detail/lz/header.hpp"

namespace {

using dglz_test::bytes_from;
using dglz_test::compress_ok;
using dglz_test::Config;
using dglz_test::Corpus;
using dglz_test::decompress_ok;
using dglz_test::mixed_bytes;
using dglz_test::random_bytes;
using dglz_test::Status;
using dglz_test::text_bytes;

const std::vector<Corpus>& all_corpora() {
    static const std::vector<Corpus> data = dglz_test::corpora();
    return data;
}

void roundtrip(const std::vector<std::byte>& data, const Config& config) {
    const std::vector<std::byte> payload = compress_ok(data, config);
    REQUIRE(!payload.empty());
    const std::vector<std::byte> decoded =
        decompress_ok(payload, static_cast<std::uint32_t>(data.size()), config);
    REQUIRE_EQ(decoded.size(), data.size());
    REQUIRE(decoded == data);
}

}  // namespace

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
    config.max_block_size = 0;
    REQUIRE_EQ(config.validate(), Status::kInvalid);
}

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

TEST(roundtrip_single_segment_mode) {
    // segment_shift 0 puts the whole block in one segment.
    const std::vector<std::byte> data = text_bytes(70000);
    for (const bool use_max : {false, true}) {
        Config config;
        config.max = use_max;
        config.segment_shift = 0;
        roundtrip(data, config);
    }
}

TEST(roundtrip_mixed_multi_segment) {
    // More than three 64 KiB segments with the default segment_shift.
    const std::vector<std::byte> data = mixed_bytes();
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
    for (const std::uint32_t lanes : {1u, 2u, 3u, 8u, 32u}) {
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
             {text_bytes(9000), mixed_bytes(), random_bytes(20000, 7)}) {
            const std::vector<std::byte> first = compress_ok(data, config);
            const std::vector<std::byte> second = compress_ok(data, config);
            REQUIRE(first == second);
        }
    }
}

TEST(header_matches_the_input) {
    const std::vector<std::byte> data = mixed_bytes();
    Config config;
    const std::vector<std::byte> payload = compress_ok(data, config);
    const auto header = digamma::codec::lz::decode_header(payload);
    REQUIRE(header.has_value());
    REQUIRE_EQ(header->uncompressed_size, static_cast<std::uint32_t>(data.size()));
    REQUIRE_EQ(header->segment_shift, std::uint8_t{16});
    REQUIRE(!header->table_per_segment);
    // Only streams that carry symbols are flagged.
    REQUIRE(header->stream_mask != 0);
    REQUIRE((header->stream_mask & ~digamma::codec::lz::kAllStreamsMask) == 0);
}

TEST(golden_payload_text_100) {
    // Byte-exact payload for a fixed input: the wire format must not drift
    // silently. Regenerate only together with a format change.
    const std::vector<std::byte> data = text_bytes(100);
    const std::vector<std::byte> payload = compress_ok(data, Config{});
    REQUIRE_EQ(dglz_test::to_hex(payload), std::string(
        "0101000064000000103f00000100000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "000000000000000000000000000000001f030000000000000000000000000000"
        "0000000000000000000000006400000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000006400640064006400c80064006400"
        "64006400640064006400640064008f0164006400c70064006400c70064006400"
        "6400640064000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000080000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000800000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000008000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000008000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000008000000000000000000000000000000000000"
        "0000000000000000000800000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000100000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000100000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000029000000550000000200000044000000"
        "0200000044000000020000004400000002000000440000000200000044000000"
        "29000000090d9d11d306740348a5386ec8c2dd00797b376ec9bdfa1b3ef7156e"
        "6684176e03000000020000000200000002000000020000000200000002000000"
        "020000001ed09150bad5400c1a92b7e208d5ba82270200000000080001000000"
        "0100008000000080000000800000008000000080000000800000000000000000"
        "0000000000000000000000000000000000000000000000000002000000000000"
        "0100080001000080000000800000008000000080000000800000008000000000"
        "0000000000000000000000000000000000000000000000000000000000020000"
        "0000000001000800010000800000008000000080000000800000008000000080"
        "0000000000000000000000000000000000000000000000000000000000000000"
        "0002000000000080000000800000008000000080000000800000008000000080"
        "0000008000000000000000000000000000000000000000000000000000000000"
        "0000000000020000000000800000008000000080000000800000008000000080"
        "0000008000000080000000000000000000000000000000000000000000000000"
        "000000000000000000"));
}

TEST(single_byte_payload_size) {
    // The overhead example of docs/DGLZ.md §11: 16-byte header, two tables,
    // two directory records and two 68-byte frame headers.
    const std::vector<std::byte> one{std::byte{0x5A}};
    const std::vector<std::byte> payload = compress_ok(one, Config{});
    REQUIRE_EQ(payload.size(), std::size_t{1192});
}

TEST(empty_input_is_rejected) {
    Config config;
    const dglz_test::Result result = digamma::codec::dglz::compress({}, config);
    REQUIRE_EQ(result.status, Status::kInvalid);
    REQUIRE(result.bytes.empty());
}

TEST(compress_rejects_bad_config) {
    const std::vector<std::byte> data = bytes_from("abcabcabcabc");
    Config config;
    config.lanes = 0;
    REQUIRE_EQ(digamma::codec::dglz::compress(data, config).status, Status::kInvalid);
    config = Config{};
    config.segment_shift = 8;
    REQUIRE_EQ(digamma::codec::dglz::compress(data, config).status, Status::kInvalid);
    config = Config{};
    config.max_window = 0;
    REQUIRE_EQ(digamma::codec::dglz::compress(data, config).status, Status::kInvalid);
}

TEST(params_of_and_params_overload) {
    // v1 now mirrors v2: params_of(Config) plus decompress(..., CodecParams).
    const std::vector<std::byte> data = text_bytes(10000);
    Config config;
    config.lanes = 4;
    const std::vector<std::byte> payload = compress_ok(data, config);
    const std::uint32_t size = static_cast<std::uint32_t>(data.size());

    const digamma::codec::dglz::CodecParams params = digamma::codec::dglz::params_of(config);
    REQUIRE(params.valid());
    REQUIRE_EQ(params.lanes, std::uint8_t{4});

    std::vector<std::byte> encoded;
    REQUIRE_EQ(digamma::codec::dglz::encode_params(params, encoded), Status::kOk);
    digamma::codec::dglz::CodecParams parsed;
    REQUIRE_EQ(digamma::codec::dglz::decode_params(encoded, parsed), Status::kOk);

    const auto result = digamma::codec::dglz::decompress(payload, size, parsed);
    REQUIRE_EQ(result.status, Status::kOk);
    REQUIRE(result.bytes == data);

    // The separate size argument is honoured on this overload too.
    REQUIRE_EQ(digamma::codec::dglz::decompress(payload, size, parsed, size - 1).status,
               Status::kInvalid);

    // Unknown version: the same error domain as decode_params() (a later
    // format is a feature), not kInvalid.
    digamma::codec::dglz::CodecParams future = parsed;
    future.version = 99;
    std::vector<std::byte> future_bytes;
    REQUIRE_EQ(digamma::codec::dglz::encode_params(future, future_bytes), Status::kOk);
    digamma::codec::dglz::CodecParams ignored;
    REQUIRE_EQ(digamma::codec::dglz::decode_params(future_bytes, ignored), Status::kUnsupported);
    REQUIRE_EQ(digamma::codec::dglz::decompress(payload, size, future).status, Status::kUnsupported);

    // An invalid configuration never narrows silently.
    Config invalid;
    invalid.lanes = 0;
    REQUIRE_EQ(digamma::codec::dglz::params_of(invalid).lanes, std::uint8_t{0});
}

TEST(decompress_rejects_bad_lanes) {
    const std::vector<std::byte> data = bytes_from("abcabcabcabc");
    Config config;
    const std::vector<std::byte> payload = compress_ok(data, config);
    config.lanes = 0;
    REQUIRE_EQ(digamma::codec::dglz::decompress(payload, static_cast<std::uint32_t>(data.size()), config).status,
               Status::kInvalid);
    config.lanes = 33;
    REQUIRE_EQ(digamma::codec::dglz::decompress(payload, static_cast<std::uint32_t>(data.size()), config).status,
               Status::kInvalid);
}
