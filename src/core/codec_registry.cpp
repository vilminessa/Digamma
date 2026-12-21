#include "codec_registry.hpp"

#include <array>
#include <cstddef>
#include <string>
#include <utility>

#include "digamma/codec/dglz/dglz.hpp"
#include "digamma/codec/dglz/params.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"
#include "digamma/codec/dglz2/params.hpp"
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
    codec::dglz::CodecParams parsed;
    const codec::dglz::Status status = codec::dglz::decode_params(params, parsed);
    if (status != codec::dglz::Status::kOk) {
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

std::vector<std::byte> dglz_encode_params() {
    return codec::dglz::encode_params(codec::dglz::CodecParams{});
}

// --- DGLZ2 (0x11) ----------------------------------------------------------

// codec_status speaks the DGLZ v1 status domain; DGLZ2 mirrors it one to one.
codec::dglz::Status dglz2_status(codec::dglz2::Status status) {
    switch (status) {
        case codec::dglz2::Status::kOk:
            return codec::dglz::Status::kOk;
        case codec::dglz2::Status::kInvalid:
            return codec::dglz::Status::kInvalid;
        case codec::dglz2::Status::kTruncated:
            return codec::dglz::Status::kTruncated;
        case codec::dglz2::Status::kCorrupt:
            return codec::dglz::Status::kCorrupt;
        case codec::dglz2::Status::kUnsupported:
            return codec::dglz::Status::kUnsupported;
        case codec::dglz2::Status::kOutOfMemory:
            return codec::dglz::Status::kOutOfMemory;
    }
    return codec::dglz::Status::kInvalid;
}

Status dglz2_decompress(std::span<const std::byte> payload, std::uint32_t uncompressed_size,
                        std::span<const std::byte> params, const CodecContext& /*context*/,
                        std::vector<std::byte>& out) {
    if (params.empty()) {
        return codec_status(codec::dglz::Status::kInvalid, "DGLZ2 parameters are required");
    }
    codec::dglz2::CodecParams parsed;
    const codec::dglz2::Status parsed_status = codec::dglz2::decode_params(params, parsed);
    if (parsed_status != codec::dglz2::Status::kOk) {
        return codec_status(dglz2_status(parsed_status), "DGLZ2 parameters");
    }
    codec::dglz2::Result result = codec::dglz2::decompress(payload, uncompressed_size, parsed);
    if (!result.ok()) {
        return codec_status(dglz2_status(result.status), "DGLZ2 decompression");
    }
    out = std::move(result.bytes);
    return {};
}

Status dglz2_validate_params(std::span<const std::byte> params) {
    codec::dglz2::CodecParams parsed;
    const codec::dglz2::Status status = codec::dglz2::decode_params(params, parsed);
    if (status != codec::dglz2::Status::kOk) {
        return codec_status(dglz2_status(status), "DGLZ2 parameters");
    }
    return {};
}

Status dglz2_compress(std::span<const std::byte> data, bool max_preset,
                      std::vector<std::byte>& out) {
    codec::dglz2::Config config;
    config.max = max_preset;
    codec::dglz2::Result result = codec::dglz2::compress(data, config);
    if (!result.ok()) {
        return codec_status(dglz2_status(result.status), "DGLZ2 compression");
    }
    out = std::move(result.bytes);
    return {};
}

std::vector<std::byte> dglz2_encode_params() {
    return codec::dglz2::encode_params(codec::dglz2::CodecParams{});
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

const CodecEntry* default_compression_codec() noexcept {
    return find_codec(format::kCodecDglz);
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
