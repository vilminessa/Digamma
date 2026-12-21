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
