// Adaptive feature selection (auto mode): the encoder drops REP / LIT
// contexts when they do not pay off, keeps them when they do, and never
// changes what a forced configuration produces.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "dglz2_test_support.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"
#include "digamma/codec/detail/dglz2/token_block.hpp"
#include "digamma/codec/detail/dglz2/streams.hpp"

namespace {

using dglz2_test::compress_ok;
using dglz2_test::Config;
using dglz2_test::decompress_ok;
using dglz2_test::layout_of;
using dglz2_test::params_of;
using dglz2_test::prose_bytes;
using dglz2_test::random_bytes;
using dglz2_test::Status;
using dglz2_test::structured_random_bytes;
using dglz2_test::text_bytes;

constexpr std::uint8_t kLitCtxFlag = 0x04;
constexpr std::uint8_t kRepFlag = 0x08;

std::uint8_t flags_of(const std::vector<std::byte>& payload) {
    return layout_of(payload).header_flags;
}

}  // namespace

TEST(auto_small_block_drops_features) {
    const std::vector<std::byte> data = text_bytes(5000);
    const Config config;
    const std::vector<std::byte> payload = compress_ok(data, config);
    REQUIRE((flags_of(payload) & kLitCtxFlag) == 0);
    REQUIRE((flags_of(payload) & kRepFlag) == 0);
    REQUIRE(decompress_ok(payload, static_cast<std::uint32_t>(data.size()), params_of(config)) == data);
}

TEST(auto_trial_picks_the_smaller_variant) {
    // text_5000 has one match with a new distance, so the parser produces the
    // same tokens with and without REP: the trial's "no features" packing is
    // exactly the rep=false packing and the result must be the smaller one.
    const std::vector<std::byte> data = text_bytes(5000);
    REQUIRE(data.size() <= digamma::codec::dglz2::kAutoTrialLimit);
    const Config automatic;
    Config forced;
    forced.adaptive = false;
    Config none;
    none.adaptive = false;
    none.rep = false;
    none.lit_ctx_bits = 0;

    const std::vector<std::byte> all_payload = compress_ok(data, forced);
    digamma::codec::dglz2::TokenBlock block;
    REQUIRE_EQ(digamma::codec::dglz2::decode_token_streams(
                   all_payload, static_cast<std::uint32_t>(data.size()), params_of(forced), block),
               Status::kOk);
    for (const std::byte code : block.streams.view(digamma::codec::dglz2::StreamIndex::kRep)) {
        REQUIRE_EQ(std::to_integer<std::uint8_t>(code), std::uint8_t{4});  // only new distances
    }

    const std::size_t auto_size = compress_ok(data, automatic).size();
    const std::size_t all_size = all_payload.size();
    const std::size_t none_size = compress_ok(data, none).size();
    REQUIRE_EQ(auto_size, std::min(all_size, none_size));
}

TEST(auto_large_rep_heavy_block_keeps_rep) {
    const std::vector<std::byte> data = prose_bytes(1u << 20);  // above kAutoTrialLimit
    REQUIRE(data.size() > digamma::codec::dglz2::kAutoTrialLimit);
    const Config config;
    const std::vector<std::byte> payload = compress_ok(data, config);
    REQUIRE((flags_of(payload) & kRepFlag) != 0);
    REQUIRE(decompress_ok(payload, static_cast<std::uint32_t>(data.size()), params_of(config)) == data);

    Config forced;
    forced.adaptive = false;
    REQUIRE(payload.size() <= compress_ok(data, forced).size());
}

TEST(auto_large_random_block_drops_features) {
    const std::vector<std::byte> data = random_bytes(2u << 20, 0xD00Du);
    const Config config;
    const std::vector<std::byte> payload = compress_ok(data, config);
    REQUIRE((flags_of(payload) & kLitCtxFlag) == 0);
    REQUIRE((flags_of(payload) & kRepFlag) == 0);
    REQUIRE(decompress_ok(payload, static_cast<std::uint32_t>(data.size()), params_of(config)) == data);
}

TEST(auto_large_low_rep_block_drops_rep) {
    // Many matches but few repeated distances (JSON repeated to 1 MiB): REP
    // does not pay for its table and frames.
    const std::vector<std::byte> data =
        dglz2_test::repeat_to(dglz2_test::json_bytes(), 1u << 20);
    const Config config;
    const std::vector<std::byte> payload = compress_ok(data, config);
    REQUIRE((flags_of(payload) & kRepFlag) == 0);
    REQUIRE(decompress_ok(payload, static_cast<std::uint32_t>(data.size()), params_of(config)) == data);
}

TEST(auto_large_literal_block_keeps_contexts) {
    // N >= 1 MiB, L >= 64 KiB and three contexts: the heuristic enables them.
    const std::vector<std::byte> data = structured_random_bytes(1u << 20, 99);
    const Config config;
    const std::vector<std::byte> payload = compress_ok(data, config);
    REQUIRE((flags_of(payload) & kLitCtxFlag) != 0);
    REQUIRE(decompress_ok(payload, static_cast<std::uint32_t>(data.size()), params_of(config)) == data);
}

TEST(forced_features_are_kept) {
    const std::vector<std::byte> data = text_bytes(5000);
    Config config;
    config.adaptive = false;
    const std::vector<std::byte> payload = compress_ok(data, config);
    REQUIRE((flags_of(payload) & kLitCtxFlag) != 0);
    REQUIRE((flags_of(payload) & kRepFlag) != 0);
    REQUIRE(decompress_ok(payload, static_cast<std::uint32_t>(data.size()), params_of(config)) == data);
}
