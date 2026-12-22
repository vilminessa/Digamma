// Unit tests for the internal codec registry (src/core/codec_registry.cpp).

#include "codec_registry.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "digamma/codec/dglz2/dglz2.hpp"
#include "digamma/core/writer.hpp"
#include "digamma/format/constants.hpp"
#include "test.hpp"

using digamma::core::CoreError;
using digamma::core::Status;
using digamma::core::detail::CodecTable;
using digamma::core::detail::CodecTableEntry;
using digamma::core::detail::decompress_codec;
using digamma::core::detail::find_codec;
using digamma::core::detail::validate_codec_table_entry;

namespace {

constexpr std::uint16_t kUnknownCodecId = 0x1234;

}  // namespace

TEST(registry_store_size_mismatch_is_a_format_error) {
    const std::vector<std::byte> payload{std::byte{1}, std::byte{2}, std::byte{3}};
    std::vector<std::byte> out;
    // STORE must expand to exactly uncompressed_size bytes.
    const Status status = decompress_codec(digamma::format::kCodecStore, payload, 4, CodecTable{}, out);
    REQUIRE_EQ(status.code(), CoreError::kFormatError);

    const Status ok = decompress_codec(digamma::format::kCodecStore, payload, 3, CodecTable{}, out);
    REQUIRE(ok.ok());
    REQUIRE_EQ(out.size(), std::size_t{3});
}

TEST(registry_dglz2_requires_a_codec_table_entry) {
    const std::vector<std::byte> payload{std::byte{1}, std::byte{2}};
    std::vector<std::byte> out;
    const Status status =
        decompress_codec(digamma::codec::dglz2::kCodecDglz2, payload, 2, CodecTable{}, out);
    REQUIRE_EQ(status.code(), CoreError::kUnsupportedEntry);
    REQUIRE(find_codec(digamma::codec::dglz2::kCodecDglz2)->params_required);
}

TEST(registry_unknown_codec_is_unsupported) {
    const std::vector<std::byte> payload{std::byte{0}};
    std::vector<std::byte> out;
    const Status status = decompress_codec(kUnknownCodecId, payload, 1, CodecTable{}, out);
    REQUIRE_EQ(status.code(), CoreError::kUnsupportedEntry);
    REQUIRE(find_codec(kUnknownCodecId) == nullptr);
}

TEST(registry_codec_table_find) {
    CodecTable table;
    CodecTableEntry entry;
    entry.codec_id = digamma::format::kCodecDglz;
    entry.name = "dglz";
    entry.params = {std::byte{7}};
    table.entries.push_back(entry);

    const std::vector<std::byte>* params = table.find(digamma::format::kCodecDglz);
    REQUIRE(params != nullptr);
    REQUIRE_EQ(params->size(), std::size_t{1});
    REQUIRE(table.find(digamma::format::kCodecStore) == nullptr);
}

TEST(registry_available_for_writing) {
    REQUIRE(digamma::core::codec_available_for_writing(digamma::format::kCodecStore));
    REQUIRE(digamma::core::codec_available_for_writing(digamma::format::kCodecDglz));
    REQUIRE(digamma::core::codec_available_for_writing(digamma::codec::dglz2::kCodecDglz2));
    REQUIRE(!digamma::core::codec_available_for_writing(kUnknownCodecId));
}

TEST(registry_name_helpers) {
    REQUIRE(digamma::core::codec_id_by_name("dglz").has_value());
    REQUIRE(!digamma::core::codec_id_by_name("lzma").has_value());
    const std::string list = digamma::core::codec_name_list();
    REQUIRE(!list.empty());
    REQUIRE(list.find("store") != std::string::npos);
    REQUIRE(list.find("dglz") != std::string::npos);
    REQUIRE(list.find("dglz2") != std::string::npos);
}

TEST(registry_validate_codec_table_entry) {
    // DGLZ accepts an empty parameter block (v1 defaults) and rejects garbage.
    REQUIRE(validate_codec_table_entry(digamma::format::kCodecDglz, {}).ok());
    const std::vector<std::byte> garbage{std::byte{1}, std::byte{2}};
    REQUIRE_EQ(validate_codec_table_entry(digamma::format::kCodecDglz, garbage).code(),
               CoreError::kCodecError);
    // Unknown ids are accepted until the codec is actually used.
    REQUIRE(validate_codec_table_entry(kUnknownCodecId, garbage).ok());
}
