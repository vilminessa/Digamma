#pragma once

// Umbrella header of the codec layer (the public API).
//
// It exposes the two block codecs (DGLZ v1, DGLZ2), the shared error domain and
// a small dispatcher by codec id. The entropy and LZ building blocks
// (digamma/codec/rans, digamma/codec/lz) stay in their own headers for
// advanced use; the DGLZ backend seam (digamma/codec/dglz/backend.hpp) is
// deliberately NOT part of this umbrella.
//
// API stability: the names in this header and in the headers it includes are
// the supported surface of the codec layer, versioned by kApiVersion. Anything
// under digamma/codec/detail/ is internal and may change without notice. The
// wire formats (docs/DGLZ.md, docs/DGLZ2.md, the rANS and LZ layer specs) are
// separate from the C++ API: they are stable per format version.
//
// Thread safety: every function here is reentrant and keeps no mutable global
// state, so different blocks can be compressed or decompressed concurrently.
// Codec configuration objects are copied per call; a RansBackend instance is
// not shared implicitly and is NOT thread-safe (it keeps metrics and scratch
// buffers), so give each thread its own.
//
// No entry point throws: allocation failures are reported as kOutOfMemory.
// The only exception is the legacy vector-returning encode_params overloads.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <span>
#include <utility>
#include <vector>

#include "digamma/codec/dglz/dglz.hpp"
#include "digamma/codec/dglz/params.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"
#include "digamma/codec/dglz2/params.hpp"
#include "digamma/codec/status.hpp"
#include "digamma/codec/stream.hpp"

namespace digamma::codec {

// Version of this public codec API. Bumped on incompatible changes.
inline constexpr std::uint32_t DIGAMMA_CODEC_API_VERSION = 1;

// Codec ids as registered in the .v6 codec table.
inline constexpr std::uint8_t kCodecStore = 0x00;
inline constexpr std::uint8_t kCodecDglz = 0x10;
inline constexpr std::uint8_t kCodecDglz2 = 0x11;

using CompressFn = Status (*)(std::span<const std::byte> data, bool max_preset,
                              std::vector<std::byte>& out);
using DecompressFn = Status (*)(std::span<const std::byte> payload, std::uint32_t expected_size,
                                std::vector<std::byte>& out);

// One codec as seen by the dispatcher below.
struct CodecEntry {
    std::uint8_t id = 0;
    const char* name = "";
    CompressFn compress = nullptr;
    DecompressFn decompress = nullptr;
};

namespace detail {

inline Status store_compress(std::span<const std::byte> data, bool /*max_preset*/,
                             std::vector<std::byte>& out) {
    try {
        out.assign(data.begin(), data.end());
        return Status::kOk;
    } catch (const std::bad_alloc&) {
        return Status::kOutOfMemory;
    }
}

inline Status store_decompress(std::span<const std::byte> payload, std::uint32_t expected_size,
                               std::vector<std::byte>& out) {
    if (payload.size() != expected_size) {
        return Status::kInvalid;
    }
    return store_compress(payload, false, out);
}

inline Status dglz_compress(std::span<const std::byte> data, bool max_preset,
                            std::vector<std::byte>& out) {
    dglz::Config config;
    config.max = max_preset;
    dglz::Result result = dglz::compress(data, config);
    if (!result.ok()) {
        return result.status;
    }
    out = std::move(result.bytes);
    return Status::kOk;
}

inline Status dglz_decompress(std::span<const std::byte> payload, std::uint32_t expected_size,
                              std::vector<std::byte>& out) {
    dglz::Result result = dglz::decompress(payload, expected_size);
    if (!result.ok()) {
        return result.status;
    }
    out = std::move(result.bytes);
    return Status::kOk;
}

inline Status dglz2_compress(std::span<const std::byte> data, bool max_preset,
                             std::vector<std::byte>& out) {
    dglz2::Config config;
    config.max = max_preset;
    dglz2::Result result = dglz2::compress(data, config);
    if (!result.ok()) {
        return result.status;
    }
    out = std::move(result.bytes);
    return Status::kOk;
}

inline Status dglz2_decompress(std::span<const std::byte> payload, std::uint32_t expected_size,
                               std::vector<std::byte>& out) {
    // Default parameters (8 lanes, 3 LIT context bits, no extra window). An
    // archive stores its own parameters in the TOC codec table and calls the
    // codec-specific entry point instead.
    dglz2::Result result = dglz2::decompress(payload, expected_size, dglz2::Config{});
    if (!result.ok()) {
        return result.status;
    }
    out = std::move(result.bytes);
    return Status::kOk;
}

inline const std::array<CodecEntry, 3>& codec_table() {
    static const std::array<CodecEntry, 3> table{{
        CodecEntry{kCodecStore, "store", &store_compress, &store_decompress},
        CodecEntry{kCodecDglz, "dglz", &dglz_compress, &dglz_decompress},
        CodecEntry{kCodecDglz2, "dglz2", &dglz2_compress, &dglz2_decompress},
    }};
    return table;
}

}  // namespace detail

// nullptr for codec ids this build does not know.
[[nodiscard]] inline const CodecEntry* find_codec(std::uint8_t id) noexcept {
    for (const CodecEntry& entry : detail::codec_table()) {
        if (entry.id == id) {
            return &entry;
        }
    }
    return nullptr;
}

[[nodiscard]] inline const char* codec_name(std::uint8_t id) noexcept {
    const CodecEntry* entry = find_codec(id);
    return entry == nullptr ? "unknown" : entry->name;
}

// Compresses one block with the codec's default parameters.
[[nodiscard]] inline Result compress(std::uint8_t codec_id, std::span<const std::byte> data,
                                     bool max_preset = false) {
    std::vector<std::byte> out;
    const CodecEntry* entry = find_codec(codec_id);
    if (entry == nullptr) {
        return {Status::kUnsupported, {}};
    }
    const Status status = entry->compress(data, max_preset, out);
    return {status, status == Status::kOk ? std::move(out) : std::vector<std::byte>{}};
}

// Decompresses one block with the codec's default parameters.
[[nodiscard]] inline Result decompress(std::uint8_t codec_id, std::span<const std::byte> payload,
                                       std::uint32_t expected_size) {
    std::vector<std::byte> out;
    const CodecEntry* entry = find_codec(codec_id);
    if (entry == nullptr) {
        return {Status::kUnsupported, {}};
    }
    const Status status = entry->decompress(payload, expected_size, out);
    return {status, status == Status::kOk ? std::move(out) : std::vector<std::byte>{}};
}

// Noexcept path of the dispatcher; see the codec-specific *_into functions.
[[nodiscard]] inline Status decompress_into(std::uint8_t codec_id, std::span<const std::byte> payload,
                                           std::span<std::byte> out) noexcept {
    switch (codec_id) {
        case kCodecStore:
            if (payload.size() != out.size()) {
                return Status::kInvalid;
            }
            // STORE is an identity codec: the caller's buffer may overlap the
            // payload, so use memmove semantics (guarded: memmove with a null
            // pointer and zero bytes is formally not allowed).
            if (!payload.empty()) {
                std::memmove(out.data(), payload.data(), payload.size());
            }
            return Status::kOk;
        case kCodecDglz:
            return dglz::decompress_into(payload, out);
        case kCodecDglz2:
            return dglz2::decompress_into(payload, out, dglz2::params_of(dglz2::Config{}));
        default:
            return Status::kUnsupported;
    }
}

[[nodiscard]] inline Status compress_into(std::uint8_t codec_id, std::span<const std::byte> data,
                                         std::span<std::byte> out, std::size_t& written,
                                         bool max_preset = false) noexcept {
    switch (codec_id) {
        case kCodecStore:
            written = data.size();
            if (written > out.size()) {
                return Status::kInvalid;
            }
            // STORE is an identity codec: the caller's buffer may overlap the
            // input, so use memmove semantics (guarded: memmove with a null
            // pointer and zero bytes is formally not allowed).
            if (!data.empty()) {
                std::memmove(out.data(), data.data(), data.size());
            }
            return Status::kOk;
        case kCodecDglz: {
            dglz::Config config;
            config.max = max_preset;
            return dglz::compress_into(data, out, written, config);
        }
        case kCodecDglz2: {
            dglz2::Config config;
            config.max = max_preset;
            return dglz2::compress_into(data, out, written, config);
        }
        default:
            return Status::kUnsupported;
    }
}

}  // namespace digamma::codec
