// REP-specific DGLZ2 tests: the REP stream is produced exactly when repeat
// distances are enabled and matches exist, it saves distance bytes, and the
// move-to-front rule survives the round trip.

#include <cstddef>
#include <cstdint>
#include <vector>

#include "dglz2_test_support.hpp"

namespace {

using dglz2_test::compress_ok;
using dglz2_test::Config;
using dglz2_test::decompress_ok;
using dglz2_test::layout_of;
using dglz2_test::params_of;
using dglz2_test::rep_bytes;
using dglz2_test::stream_raw_totals;

constexpr std::uint8_t kRepHeaderFlag = 0x08;
constexpr std::uint8_t kRepStreamBit = 0x40;

}  // namespace

TEST(rep_stream_is_used_for_repeated_distances) {
    const std::vector<std::byte> data = rep_bytes(64 * 1024);
    Config config;
    config.adaptive = false;
    const std::vector<std::byte> payload = compress_ok(data, config);
    const auto layout = layout_of(payload);
    REQUIRE((layout.header_flags & kRepHeaderFlag) != 0);
    REQUIRE((layout.stream_mask & kRepStreamBit) != 0);

    const std::vector<std::byte> decoded =
        decompress_ok(payload, static_cast<std::uint32_t>(data.size()), params_of(config));
    REQUIRE(decoded == data);
}

TEST(rep_stream_is_absent_when_rep_is_disabled) {
    const std::vector<std::byte> data = rep_bytes(64 * 1024);
    Config config;
    config.rep = false;
    const std::vector<std::byte> payload = compress_ok(data, config);
    const auto layout = layout_of(payload);
    REQUIRE((layout.header_flags & kRepHeaderFlag) == 0);
    REQUIRE((layout.stream_mask & kRepStreamBit) == 0);

    const std::vector<std::byte> decoded =
        decompress_ok(payload, static_cast<std::uint32_t>(data.size()), params_of(config));
    REQUIRE(decoded == data);
}

TEST(rep_saves_distance_bytes) {
    const std::vector<std::byte> data = rep_bytes(64 * 1024);
    Config with_rep;
    with_rep.adaptive = false;
    const std::vector<std::byte> rep_payload = compress_ok(data, with_rep);
    Config without_rep;
    without_rep.rep = false;
    without_rep.adaptive = false;
    const std::vector<std::byte> plain_payload = compress_ok(data, without_rep);

    // D0/D1/D2 are only written for new distances once REP is on.
    const auto rep_totals = stream_raw_totals(rep_payload, layout_of(rep_payload));
    const auto plain_totals = stream_raw_totals(plain_payload, layout_of(plain_payload));
    REQUIRE(rep_totals[3] + rep_totals[4] + rep_totals[5] <
            plain_totals[3] + plain_totals[4] + plain_totals[5]);
}

TEST(rep_max_preset_roundtrip) {
    const std::vector<std::byte> data = rep_bytes(200 * 1024);
    Config config;
    config.max = true;
    config.adaptive = false;
    const std::vector<std::byte> payload = compress_ok(data, config);
    REQUIRE((layout_of(payload).stream_mask & kRepStreamBit) != 0);
    REQUIRE(decompress_ok(payload, static_cast<std::uint32_t>(data.size()), params_of(config)) == data);
}
