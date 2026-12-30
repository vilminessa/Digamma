// Unit tests for the internal codec registry (src/core/codec_registry.cpp).

#include "codec_registry.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "digamma/codec/dglz2/backend.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"
#include "digamma/codec/media/media.hpp"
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

class SpyBlockBackend final : public digamma::codec::dglz2::BlockBackend {
public:
    SpyBlockBackend() : cpu_(digamma::codec::dglz2::make_cpu_block_backend()) {}

    [[nodiscard]] const char* name() const noexcept override { return "test-spy"; }

    [[nodiscard]] digamma::codec::dglz2::BackendError decode(
        std::span<const digamma::codec::dglz2::BlockDecodeJob> blocks,
        std::span<std::byte> out,
        std::span<digamma::codec::dglz2::Status> statuses) override {
        ++calls;
        return cpu_->decode(blocks, out, statuses);
    }

    [[nodiscard]] digamma::codec::dglz2::BlockMetrics take_metrics() noexcept override {
        return cpu_->take_metrics();
    }

    std::size_t calls = 0;

private:
    std::unique_ptr<digamma::codec::dglz2::BlockBackend> cpu_;
};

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
    REQUIRE(digamma::core::codec_available_for_writing(digamma::codec::media::kCodecMedia));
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
    REQUIRE(list.find("media") != std::string::npos);
    REQUIRE_EQ(digamma::core::codec_id_by_name("media").value(),
               digamma::codec::media::kCodecMedia);
}

TEST(registry_validate_codec_table_entry) {
    // DGLZ accepts an empty parameter block (v1 defaults) and rejects garbage.
    REQUIRE(validate_codec_table_entry(digamma::format::kCodecDglz, {}).ok());
    const std::vector<std::byte> garbage{std::byte{1}, std::byte{2}};
    REQUIRE_EQ(validate_codec_table_entry(digamma::format::kCodecDglz, garbage).code(),
               CoreError::kCodecError);
    std::vector<std::byte> media_params;
    REQUIRE_EQ(digamma::codec::media::encode_params(
                   digamma::codec::media::params_of(digamma::codec::media::Config{}),
                   media_params),
               digamma::codec::Status::kOk);
    REQUIRE(validate_codec_table_entry(digamma::codec::media::kCodecMedia, media_params).ok());
    // Unknown ids are accepted until the codec is actually used.
    REQUIRE(validate_codec_table_entry(kUnknownCodecId, garbage).ok());
}

TEST(registry_media_decoder_keeps_v1_and_accepts_v2) {
    const std::vector<std::byte> raw(4096, std::byte{'x'});
    const auto legacy = digamma::codec::media::compress(raw);
    REQUIRE_EQ(legacy.status, digamma::codec::Status::kOk);
    REQUIRE_EQ(legacy.bytes[0], static_cast<std::byte>(digamma::codec::media::kPayloadVersion));

    digamma::codec::media::Params media_params =
        digamma::codec::media::params_of(digamma::codec::media::Config{});
    std::vector<std::byte> encoded_params;
    REQUIRE_EQ(digamma::codec::media::encode_params(media_params, encoded_params),
               digamma::codec::Status::kOk);
    CodecTable table;
    table.entries.push_back({digamma::codec::media::kCodecMedia, "media", encoded_params});
    std::vector<std::byte> decoded;
    REQUIRE(decompress_codec(digamma::codec::media::kCodecMedia, legacy.bytes,
                             static_cast<std::uint32_t>(raw.size()), table, decoded)
                .ok());
    REQUIRE(decoded == raw);

    const auto recipe0 = digamma::codec::media::compress_v2_recipe0(raw);
    REQUIRE_EQ(recipe0.status, digamma::codec::Status::kOk);
    REQUIRE_EQ(recipe0.bytes[0],
               static_cast<std::byte>(digamma::codec::media::kPayloadVersion2));
    decoded.clear();
    REQUIRE(decompress_codec(digamma::codec::media::kCodecMedia, recipe0.bytes,
                             static_cast<std::uint32_t>(raw.size()), table, decoded)
                .ok());
    REQUIRE(decoded == raw);
}

TEST(registry_media_forwards_dglz2_backend_to_inner_v1_and_v2_recipe_streams) {
    const std::vector<std::byte> raw(64 * 1024, std::byte{'x'});
    const auto legacy = digamma::codec::media::compress(raw);
    REQUIRE_EQ(legacy.status, digamma::codec::Status::kOk);
    REQUIRE_EQ(legacy.bytes[0],
               static_cast<std::byte>(digamma::codec::media::kPayloadVersion));

    const auto recipe0 = digamma::codec::media::compress_v2_recipe0(raw);
    REQUIRE_EQ(recipe0.status, digamma::codec::Status::kOk);
    REQUIRE_EQ(recipe0.bytes[0],
               static_cast<std::byte>(digamma::codec::media::kPayloadVersion2));

    digamma::codec::media::Params media_params =
        digamma::codec::media::params_of(digamma::codec::media::Config{});
    std::vector<std::byte> encoded_params;
    REQUIRE_EQ(digamma::codec::media::encode_params(media_params, encoded_params),
               digamma::codec::Status::kOk);
    CodecTable table;
    table.entries.push_back(
        {digamma::codec::media::kCodecMedia, "media", std::move(encoded_params)});

    SpyBlockBackend backend;
    digamma::core::detail::CodecContext context;
    context.dglz2_backend = &backend;
    std::vector<std::byte> decoded;
    Status status = decompress_codec(digamma::codec::media::kCodecMedia, legacy.bytes,
                                     static_cast<std::uint32_t>(raw.size()), table, decoded,
                                     context);

    REQUIRE(status.ok());
    REQUIRE_EQ(backend.calls, std::size_t{1});
    REQUIRE(decoded == raw);

    decoded.clear();
    status = decompress_codec(digamma::codec::media::kCodecMedia, recipe0.bytes,
                              static_cast<std::uint32_t>(raw.size()), table, decoded, context);
    REQUIRE(status.ok());
    REQUIRE_EQ(backend.calls, std::size_t{2});
    REQUIRE(decoded == raw);
}
