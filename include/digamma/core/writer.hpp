#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "digamma/core/errors.hpp"
#include "digamma/core/progress.hpp"
#include "digamma/core/resources.hpp"

namespace digamma::core {

// Default size of one solid block: 4 MiB, the .v6 default.
inline constexpr std::uint32_t default_block_size = 4u << 20;

// Default alignment of block starts: 4 KiB, the .v6 default.
inline constexpr std::uint32_t default_block_alignment = 4096;

// How block payloads are compressed. The compressed payload is always compared
// with the uncompressed size: a block that would not get strictly smaller is
// stored.
enum class Compression : std::uint8_t {
    kStore,  // STORE only: the block codec is never invoked
    kAuto,   // try the codec "fast", keep it only when strictly smaller (default)
    kFast,   // try the codec "fast", fall back to STORE when not smaller
    kMax,    // try the codec "max", fall back to STORE when not smaller
};

struct AddOptions {
    // Target size of one solid block. Must be a multiple of 4096 in
    // [256 KiB, 256 MiB] (the .v6 default_block_size limits).
    std::uint32_t block_size = default_block_size;
    // Alignment of block starts (and of the TOC when there are no blocks) in
    // bytes: 512, 4096 or 65536. The default is 4096; 512 removes most of the
    // padding from small archives, while 4096 suits mmap/direct I/O of large
    // ones. Any other value is rejected with kInvalidArgument.
    std::uint32_t block_alignment = default_block_alignment;
    Compression compression = Compression::kAuto;
    // Codec id for block payloads: 0x00 STORE, 0x10 DGLZ, 0x11 DGLZ2, or
    // 0x12 MEDIA. Empty keeps the default (DGLZ2, 0x11). STORE never compresses, whatever the
    // compression policy says; another id must be registered in this build
    // with a compressor (create_archive rejects it with kUnsupportedEntry
    // otherwise). The codec table of the TOC describes every codec actually
    // used by a block.
    std::optional<std::uint16_t> codec;
    // Number of compression workers. 1 (default) keeps the historical
    // single-threaded behaviour; the archive bytes do not depend on it.
    int threads = 1;
    // Optional progress sink. Called from the internal writer thread, one
    // event at a time (never concurrently); it must not throw.
    std::function<void(const ProgressEvent&)> progress;
    // Polled between files, blocks and read chunks. When set, the operation
    // stops with CoreError::kInterrupted and the temporary archive is removed.
    std::atomic_bool* cancel = nullptr;
    // Resource limits for this operation (device, VRAM, power, parallelism).
    // Resolved through ResourceScope before any work starts; device = -1
    // forces the CPU. The writer itself never uses an accelerator backend.
    ResourceLimits resources{};
    // Overrides the META creation timestamp (ns since the Unix epoch). Empty
    // writes the current time; tests and reproducible builds set it so two
    // runs can produce byte-identical archives.
    std::optional<std::int64_t> created_ns;
};

// Creates `archive` from `items`. Files and directories are walked
// recursively; a directory keeps its own name as the first archive segment
// (the relative path is taken from the item's parent directory). Two items
// that produce the same archive path are rejected with kDuplicateEntry.
//
// Blocks are solid: file contents are appended to the current block buffer,
// and a full block is compressed with the codec chosen by the compression
// policy (or stored when compression does not help). The TOC is written
// uncompressed, BLKX when there is at least one block, and no PATHX / FILE_HASH
// in v1. Every codec used by a block gets a TOC codec table entry with the
// parameters of the encoder configuration that produced the blocks.
//
// With AddOptions::threads > 1 blocks are compressed by a pool while a writer
// thread commits them in block order; the resulting archive is byte-identical
// to the single-threaded one.
//
// The archive is written to a temporary file next to the destination and
// atomically renamed into place on success; the temporary file is removed on
// failure, including cancellation.
[[nodiscard]] Result<void> create_archive(const std::filesystem::path& archive,
                                         std::span<const std::filesystem::path> items,
                                         const AddOptions& options = {});

// Resolves a codec name ("store", "dglz", "dglz2", "media") to its numeric id. Returns
// nullopt for a name this build does not know.
[[nodiscard]] std::optional<std::uint16_t> codec_id_by_name(std::string_view name) noexcept;

// Lists the codecs this build knows in registry order, e.g.
// "store, dglz, dglz2 or media" (for help and error messages).
[[nodiscard]] std::string codec_name_list();

// True when the writer can produce blocks with codec `id` in this build: the
// codec is registered and either is STORE or has a compressor.
[[nodiscard]] bool codec_available_for_writing(std::uint16_t id) noexcept;

}  // namespace digamma::core
