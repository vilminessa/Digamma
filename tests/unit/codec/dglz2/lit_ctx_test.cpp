// LIT context tests: the presence bitmap, sparse tables, the per-segment
// context reset and the "selected context without a table" rule.

#include <cstddef>
#include <cstdint>
#include <vector>

#include "dglz2_test_support.hpp"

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

std::vector<std::size_t> present_contexts(std::uint8_t presence) {
    std::vector<std::size_t> contexts;
    for (std::size_t context = 0; context < 8; ++context) {
        if ((presence & (1u << context)) != 0) {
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
    const std::vector<std::byte> payload = compress_ok(data, config);
    const auto layout = layout_of(payload);
    REQUIRE((layout.header_flags & kLitCtxHeaderFlag) != 0);
    REQUIRE(popcount(layout.presence) > 1);  // a real context model
    REQUIRE(layout.bitmap_bytes == 1);       // lit_ctx_bits = 3
    REQUIRE(decompress_ok(payload, static_cast<std::uint32_t>(data.size()), params_of(config)) == data);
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
    const auto params = params_of(config);
    const std::vector<std::byte> original = compress_ok(data, config);
    const auto layout = layout_of(original);
    const std::vector<std::size_t> contexts = present_contexts(layout.presence);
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
