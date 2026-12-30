#pragma once

// Internal codec registry of the core layer. Every codec the build can
// decompress (and, when it can, compress) is described by one CodecEntry, so
// the archive reader and writer dispatch by id instead of naming codecs.
//
// Adding a codec:
//   1. implement the codec in src/codec (outside this module),
//   2. add a DecompressFn / ValidateParamsFn / CompressFn / EncodeParamsFn
//      adapter here (codec_registry.cpp),
//   3. append its CodecEntry to the table, with params_required = true when
//      the TOC codec table entry is mandatory.
// No other file in core needs to change.

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "digamma/core/errors.hpp"

namespace digamma::codec::dglz {
class RansBackend;  // include/digamma/codec/dglz/backend.hpp
}

namespace digamma::codec::dglz2 {
class BlockBackend;  // include/digamma/codec/dglz2/backend.hpp
}

namespace digamma::core::detail {

// One parameter set from the TOC codec table.
struct CodecTableEntry {
    std::uint16_t codec_id = 0;
    std::string name;  // UTF-8, informational
    std::vector<std::byte> params;
};

// The TOC codec table of an opened archive.
class CodecTable {
public:
    // Parameters of `id`, or nullptr when the table has no entry for it.
    [[nodiscard]] const std::vector<std::byte>* find(std::uint16_t id) const noexcept;

    std::vector<CodecTableEntry> entries;
};

// Resource context handed to the codec adapters. `rans_backend` (not owned)
// lets the DGLZ decoder offload the rANS entropy stage to an accelerator;
// `dglz2_backend` does the same for the whole DGLZ2 block decode (entropy plus
// LZ reconstruction) and is forwarded to nested MEDIA DGLZ2 recipe streams.
// nullptr keeps the CPU path. The owner must outlive every decode call.
struct CodecContext {
    codec::dglz::RansBackend* rans_backend = nullptr;
    codec::dglz2::BlockBackend* dglz2_backend = nullptr;
};

// Decompresses one payload into `out`. `params` is the codec table entry, or
// empty when the table has none (the codec applies its v1 defaults).
using DecompressFn = Status (*)(std::span<const std::byte> payload, std::uint32_t uncompressed_size,
                                std::span<const std::byte> params, const CodecContext& context,
                                std::vector<std::byte>& out);

// Validates a codec table parameter block.
using ValidateParamsFn = Status (*)(std::span<const std::byte> params);

// Compresses one block. `max_preset` selects the highest-ratio settings.
// The caller keeps `out` only when it is strictly smaller than the input.
using CompressFn = Status (*)(std::span<const std::byte> data, bool max_preset,
                              std::vector<std::byte>& out);

// Optional writer hook for codecs that need per-block metadata. The legacy
// CompressFn remains the dispatch path for every codec without this hook.
using ContextCompressFn = Status (*)(std::span<const std::byte> data, bool max_preset,
                                      std::span<const std::byte> block_context,
                                      std::span<const std::byte> alternate_context,
                                      std::vector<std::byte>& out);

// Serialises the parameter block describing a block encoded with the given
// preset into `out`. Uses the codec's noexcept encode overload, so an
// allocation failure is reported as a Status (kOutOfMemory) instead of
// escaping as an exception.
using EncodeParamsFn = Status (*)(bool max_preset, std::vector<std::byte>& out);

// One codec known to this build.
struct CodecEntry {
    std::uint16_t id = 0;
    const char* name = "";
    DecompressFn decompress = nullptr;
    ValidateParamsFn validate_params = nullptr;
    // true: decoding requires a TOC codec table entry (no defaults).
    bool params_required = false;
    // Writer side; nullptr when the codec is read-only.
    CompressFn compress = nullptr;
    EncodeParamsFn encode_params = nullptr;
    ContextCompressFn compress_with_context = nullptr;
};

// nullptr for codec ids this build does not know.
[[nodiscard]] const CodecEntry* find_codec(std::uint16_t id) noexcept;

// nullptr for codec names this build does not know. Used by the CLI's
// --codec option to map a name to an id.
[[nodiscard]] const CodecEntry* find_codec_by_name(std::string_view name) noexcept;

// Validates one codec table entry. Unknown codec ids are accepted (they are
// only an error when the codec is actually used).
[[nodiscard]] Status validate_codec_table_entry(std::uint16_t codec_id,
                                                std::span<const std::byte> params);

// Resolves the codec and its parameters and decompresses into `out`.
// Unknown codec -> kUnsupportedEntry; a codec with params_required and no
// table entry -> kUnsupportedEntry. `context` carries the resource backend of
// the operation (default: no backend, CPU only).
[[nodiscard]] Status decompress_codec(std::uint16_t codec_id, std::span<const std::byte> payload,
                                      std::uint32_t uncompressed_size, const CodecTable& table,
                                      std::vector<std::byte>& out,
                                      const CodecContext& context = {});

}  // namespace digamma::core::detail
