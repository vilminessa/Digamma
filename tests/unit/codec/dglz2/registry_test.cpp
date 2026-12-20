// Registry tests: the DGLZ2 entry is registered, its adapters dispatch, and a
// DGLZ2 block requires a codec table entry. The registry is the private header
// of the core layer (src/core), included here on purpose as the design allows.

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "codec_registry.hpp"
#include "dglz2_test_support.hpp"
#include "digamma/codec/dglz2/params.hpp"
#include "digamma/core/errors.hpp"
#include "test.hpp"

namespace {

using dglz2_test::compress_ok;
using dglz2_test::Config;
using dglz2_test::params_of;
using digamma::codec::dglz2::encode_params;
using digamma::core::detail::CodecEntry;
using digamma::core::detail::CodecTable;
using digamma::core::detail::CodecTableEntry;
using digamma::core::detail::decompress_codec;
using digamma::core::detail::find_codec;
using digamma::core::detail::validate_codec_table_entry;
using digamma::core::CoreError;
using digamma::core::Status;

constexpr std::uint16_t kDglz2Id = 0x11;

CodecTable table_with(std::vector<std::byte> params) {
    CodecTable table;
    table.entries.push_back(CodecTableEntry{kDglz2Id, "dglz2", std::move(params)});
    return table;
}

}  // namespace

TEST(registry_dglz2_entry) {
    const CodecEntry* entry = find_codec(kDglz2Id);
    REQUIRE(entry != nullptr);
    REQUIRE_EQ(std::string(entry->name), std::string("dglz2"));
    REQUIRE(entry->params_required);
    REQUIRE(entry->decompress != nullptr);
    REQUIRE(entry->validate_params != nullptr);
    REQUIRE(entry->compress != nullptr);
    REQUIRE(entry->encode_params != nullptr);
}

TEST(registry_dglz2_decompress_through_table) {
    const std::vector<std::byte> data = dglz2_test::text_bytes(10000);
    const Config config;
    const std::vector<std::byte> payload = compress_ok(data, config);
    const CodecTable table = table_with(encode_params(params_of(config)));

    std::vector<std::byte> out;
    REQUIRE(decompress_codec(kDglz2Id, payload, static_cast<std::uint32_t>(data.size()), table, out).ok());
    REQUIRE(out == data);
}

TEST(registry_dglz2_requires_codec_table_entry) {
    const std::vector<std::byte> data = dglz2_test::text_bytes(10000);
    const std::vector<std::byte> payload = compress_ok(data, Config{});
    std::vector<std::byte> out;
    const Status status =
        decompress_codec(kDglz2Id, payload, static_cast<std::uint32_t>(data.size()), CodecTable{}, out);
    REQUIRE_EQ(status.code(), CoreError::kUnsupportedEntry);
}

TEST(registry_dglz2_bad_params_are_a_codec_error) {
    const std::vector<std::byte> data = dglz2_test::text_bytes(10000);
    const std::vector<std::byte> payload = compress_ok(data, Config{});
    std::vector<std::byte> params = encode_params(params_of(Config{}));
    params[0] = std::byte{1};  // DGLZ v1 params, not DGLZ2
    const CodecTable table = table_with(params);

    std::vector<std::byte> out;
    const Status status =
        decompress_codec(kDglz2Id, payload, static_cast<std::uint32_t>(data.size()), table, out);
    REQUIRE_EQ(status.code(), CoreError::kCodecError);
}

TEST(registry_dglz2_validate_params) {
    REQUIRE(validate_codec_table_entry(kDglz2Id, encode_params(params_of(Config{}))).ok());

    std::vector<std::byte> garbage{std::byte{2}, std::byte{8}};
    REQUIRE_EQ(validate_codec_table_entry(kDglz2Id, garbage).code(), CoreError::kCodecError);

    // Unknown codec ids are accepted until the codec is used.
    REQUIRE(validate_codec_table_entry(0x12, garbage).ok());
}
