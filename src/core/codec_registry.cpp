#include "codec_registry.hpp"

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "digamma/codec/dglz/dglz.hpp"
#include "digamma/codec/dglz/params.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"
#include "digamma/codec/dglz2/params.hpp"
#include "digamma/core/writer.hpp"
#include "digamma/format/constants.hpp"
#include "error_map.hpp"

namespace digamma::core::detail {
namespace {

std::string codec_id_text(std::uint16_t id) {
    constexpr char kDigits[] = "0123456789abcdef";
    std::string text = "0x";
    text.push_back(kDigits[(id >> 12) & 0x0F]);
    text.push_back(kDigits[(id >> 8) & 0x0F]);
    text.push_back(kDigits[(id >> 4) & 0x0F]);
    text.push_back(kDigits[id & 0x0F]);
    return text;
}

// --- STORE (0x00) ----------------------------------------------------------

Status store_decompress(std::span<const std::byte> payload, std::uint32_t uncompressed_size,
                        std::span<const std::byte> /*params*/, const CodecContext& /*context*/,
                        std::vector<std::byte>& out) {
    if (payload.size() != uncompressed_size) {
        return Status(CoreError::kFormatError, "STORE payload size mismatch");
    }
    out.assign(payload.begin(), payload.end());
    return {};
}

Status store_validate_params(std::span<const std::byte> /*params*/) {
    return {};  // STORE has no parameters
}

// --- DGLZ (0x10) -----------------------------------------------------------

Status dglz_decompress(std::span<const std::byte> payload, std::uint32_t uncompressed_size,
                       std::span<const std::byte> params, const CodecContext& context,
                       std::vector<std::byte>& out) {
    codec::dglz::Config config;
    config.rans_backend = context.rans_backend;
    if (!params.empty()) {
        codec::dglz::CodecParams parsed;
        const codec::dglz::Status parsed_status = codec::dglz::decode_params(params, parsed);
        if (parsed_status != codec::dglz::Status::kOk) {
            return codec_status(parsed_status, "DGLZ parameters");
        }
        config.lanes = parsed.lanes;
        config.segment_shift = parsed.segment_shift;
        config.max_window = parsed.window == 0 ? codec::dglz::Config{}.max_window : parsed.window;
    }
    const codec::dglz::Result result = codec::dglz::decompress(payload, uncompressed_size, config);
    if (!result.ok()) {
        return codec_status(result.status, "DGLZ decompression");
    }
    out = std::move(result.bytes);
    return {};
}

Status dglz_validate_params(std::span<const std::byte> params) {
    if (params.empty()) {
        return {};  // no table entry: the decoder runs with its v1 defaults
    }
    codec::dglz::CodecParams parsed;
    const codec::Status status = codec::dglz::decode_params(params, parsed);
    if (status != codec::Status::kOk) {
        return codec_status(status, "DGLZ parameters");
    }
    return {};
}

Status dglz_compress(std::span<const std::byte> data, bool max_preset,
                     std::vector<std::byte>& out) {
    codec::dglz::Config config;
    config.max = max_preset;
    const codec::dglz::Result result = codec::dglz::compress(data, config);
    if (!result.ok()) {
        return codec_status(result.status, "DGLZ compression");
    }
    out = std::move(result.bytes);
    return {};
}

Status dglz_encode_params(bool max_preset, std::vector<std::byte>& out) {
    // The writer compresses with this exact config (see dglz_compress), so the
    // TOC codec table describes what the blocks were encoded with.
    codec::dglz::Config config;
    config.max = max_preset;
    return codec_status(codec::dglz::encode_params(codec::dglz::params_of(config), out),
                        "DGLZ parameters");
}

// --- DGLZ2 (0x11) ----------------------------------------------------------

Status dglz2_decompress(std::span<const std::byte> payload, std::uint32_t uncompressed_size,
                        std::span<const std::byte> params, const CodecContext& context,
                        std::vector<std::byte>& out) {
    if (params.empty()) {
        return codec_status(codec::Status::kInvalid, "DGLZ2 parameters are required");
    }
    codec::dglz2::CodecParams parsed;
    const codec::Status parsed_status = codec::dglz2::decode_params(params, parsed);
    if (parsed_status != codec::Status::kOk) {
        return codec_status(parsed_status, "DGLZ2 parameters");
    }
    out.resize(uncompressed_size);
    const codec::Status status =
        codec::dglz2::decompress_into(payload, out, parsed, codec::dglz2::kMaxBlockSize,
                                     context.dglz2_backend);
    if (status != codec::Status::kOk) {
        return codec_status(status, "DGLZ2 decompression");
    }
    return {};
}

Status dglz2_validate_params(std::span<const std::byte> params) {
    codec::dglz2::CodecParams parsed;
    const codec::Status status = codec::dglz2::decode_params(params, parsed);
    if (status != codec::Status::kOk) {
        return codec_status(status, "DGLZ2 parameters");
    }
    return {};
}

Status dglz2_compress(std::span<const std::byte> data, bool max_preset,
                      std::vector<std::byte>& out) {
    codec::dglz2::Config config;
    config.max = max_preset;
    codec::dglz2::Result result = codec::dglz2::compress(data, config);
    if (!result.ok()) {
        return codec_status(result.status, "DGLZ2 compression");
    }
    out = std::move(result.bytes);
    return {};
}

Status dglz2_encode_params(bool max_preset, std::vector<std::byte>& out) {
    // Derived from the encoder configuration through params_of(), the same
    // mapping the decoder uses, instead of a hand-written parameter block.
    codec::dglz2::Config config;
    config.max = max_preset;
    return codec_status(codec::dglz2::encode_params(codec::dglz2::params_of(config), out),
                        "DGLZ2 parameters");
}

// --- Registry -------------------------------------------------------------

constexpr std::array<CodecEntry, 3> kCodecs{{
    // id, name, decompress, validate, params_required, compress, encode_params
    CodecEntry{format::kCodecStore, "store", &store_decompress, &store_validate_params, false,
               nullptr, nullptr},
    CodecEntry{format::kCodecDglz, "dglz", &dglz_decompress, &dglz_validate_params, false,
               &dglz_compress, &dglz_encode_params},
    CodecEntry{codec::dglz2::kCodecDglz2, "dglz2", &dglz2_decompress, &dglz2_validate_params,
               true, &dglz2_compress, &dglz2_encode_params},
}};

}  // namespace

const std::vector<std::byte>* CodecTable::find(std::uint16_t id) const noexcept {
    for (const CodecTableEntry& entry : entries) {
        if (entry.codec_id == id) {
            return &entry.params;
        }
    }
    return nullptr;
}

const CodecEntry* find_codec(std::uint16_t id) noexcept {
    for (const CodecEntry& codec : kCodecs) {
        if (codec.id == id) {
            return &codec;
        }
    }
    return nullptr;
}

const CodecEntry* find_codec_by_name(std::string_view name) noexcept {
    for (const CodecEntry& codec : kCodecs) {
        if (name == codec.name) {
            return &codec;
        }
    }
    return nullptr;
}

Status validate_codec_table_entry(std::uint16_t codec_id, std::span<const std::byte> params) {
    const CodecEntry* codec = find_codec(codec_id);
    if (codec == nullptr || codec->validate_params == nullptr) {
        return {};  // unknown ids are allowed until the codec is used
    }
    return codec->validate_params(params);
}

Status decompress_codec(std::uint16_t codec_id, std::span<const std::byte> payload,
                        std::uint32_t uncompressed_size, const CodecTable& table,
                        std::vector<std::byte>& out, const CodecContext& context) {
    const CodecEntry* codec = find_codec(codec_id);
    if (codec == nullptr) {
        return Status(CoreError::kUnsupportedEntry,
                      "codec " + codec_id_text(codec_id) + " is not supported by this build");
    }
    const std::vector<std::byte>* params = table.find(codec_id);
    if (params == nullptr) {
        if (codec->params_required) {
            return Status(CoreError::kUnsupportedEntry,
                          std::string("codec '") + codec->name +
                              "' requires an entry in the TOC codec table");
        }
        return codec->decompress(payload, uncompressed_size, {}, context, out);
    }
    return codec->decompress(payload, uncompressed_size, *params, context, out);
}

}  // namespace digamma::core::detail

namespace digamma::core {

std::optional<std::uint16_t> codec_id_by_name(std::string_view name) noexcept {
    const detail::CodecEntry* codec = detail::find_codec_by_name(name);
    if (codec == nullptr) {
        return std::nullopt;
    }
    return codec->id;
}

bool codec_available_for_writing(std::uint16_t id) noexcept {
    const detail::CodecEntry* codec = detail::find_codec(id);
    if (codec == nullptr) {
        return false;
    }
    // STORE needs no compressor: the writer copies the payload as-is.
    return id == format::kCodecStore || codec->compress != nullptr;
}

std::string codec_name_list() {
    std::string list;
    for (std::size_t index = 0; index < detail::kCodecs.size(); ++index) {
        if (index != 0) {
            list += index + 1 == detail::kCodecs.size() ? " or " : ", ";
        }
        list += detail::kCodecs[index].name;
    }
    return list;
}

}  // namespace digamma::core
