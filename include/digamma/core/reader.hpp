#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "digamma/core/errors.hpp"
#include "digamma/core/progress.hpp"
#include "digamma/core/resources.hpp"

namespace digamma::core {

// One TOC entry as reported by list_archive().
struct EntryInfo {
    std::string path;        // full path built from PARENT chains, '/' separated
    std::uint8_t type = 0;    // format::EntryType (0 file, 1 dir, ...)
    std::uint64_t size = 0;   // SIZE (files), 0 otherwise
    // Estimated share of the on-disk block payload: for every extent
    // ceil(length * block.compressed_size / block.uncompressed_size). In a
    // solid archive the exact per-entry compressed size does not exist; STORE
    // blocks therefore report exactly `size`.
    std::uint64_t compressed = 0;
    std::int64_t mtime_ns = 0;  // absolute ns since the Unix epoch, 0 when absent
    std::uint32_t mode = 0;
    std::uint32_t dos_attr = 0;
};

// Reads the header, footer, TOC and block index and returns one record per
// TOC entry in archive order. Block payloads are not read (verification level
// `l`, FORMAT.md §12.1): only structures are checked, so archives using a
// codec this build does not know can still be listed.
[[nodiscard]] Result<std::vector<EntryInfo>> list_archive(const std::filesystem::path& archive);

// What to do when the destination already exists during extraction.
enum class OverwriteMode : std::uint8_t {
    kNone,       // stop with kExists (default)
    kSkip,       // keep the existing entry and continue; listed in the final status message
    kAll,        // replace existing files
    kRename,     // write the new entry under a free name "name (1).ext"
    kRenameNew,  // rename the existing entry to "name (1).ext", then write the new one
};

struct ExtractOptions {
    std::filesystem::path out_dir;
    OverwriteMode overwrite = OverwriteMode::kNone;
    // Extract-flat: every file lands directly in out_dir under its base name.
    // Directories are not created and name collisions follow `overwrite`.
    bool strip_paths = false;
    // Wildcards over the '/'-separated relative path (fs::wildcard_match).
    // Empty includes = everything. Excludes win over includes.
    std::vector<std::string> includes;
    std::vector<std::string> excludes;
    // Optional progress sink, called on the calling thread. Must not throw.
    std::function<void(const ProgressEvent&)> progress;
    // Polled between entries, blocks and extents. When set, the operation
    // stops with CoreError::kInterrupted; files are only published atomically,
    // so the output directory never contains a partial file.
    std::atomic_bool* cancel = nullptr;
    // false (default): blocks whose BLKF_CHECKSUM algorithm this build cannot
    // verify (reserved algorithms 2..4) are extracted anyway and the result
    // message carries a warning. true: such a block is an error
    // (kUnsupportedEntry).
    bool strict_checksums = false;
    // Resource limits for this operation; device = -1 forces the CPU.
    // Blocks are decoded through the resolved rANS backend.
    ResourceLimits resources{};
    // Number of block decode workers. 1 (default) keeps the historical
    // sequential path with a single-block cache; N > 1 decodes blocks in
    // parallel through an N-slot LRU cache. The output files do not depend on
    // it.
    int threads = 1;
};

// Extracts every selected TOC entry below options.out_dir.
//
// Safety: each path is checked with fs::classify_relative_path before anything
// is written; a path that fails (absolute, drive, '..', reserved name, ...)
// aborts the extraction with kUnsafePath. Nothing is ever written outside
// out_dir. Parent components that are symbolic links are rejected as well.
//
// Files are written to a temporary file and renamed into place, so an error or
// cancellation never leaves a partially written file. Directories are created
// first (pre-order) and their mtime is restored after their children, best
// effort. File mtimes are restored best effort too. Symlink / hardlink /
// special entries are rejected with kUnsupportedEntry.
//
// On success with OverwriteMode::kSkip or with blocks whose checksum could not
// be verified, the returned status is ok but carries a warning message
// (status().message()), never an error.
//
// Blocks are decompressed on demand and verified as they are extracted
// (FORMAT.md §12.1); the whole archive is never held in memory. With
// ExtractOptions::threads > 1 a pool decodes blocks ahead of the extraction
// loop through a bounded LRU cache; the files written are identical to the
// sequential path. Codec parameters come from the TOC codec table; a block
// whose codec this build does not support fails with kUnsupportedEntry.
[[nodiscard]] Result<void> extract_archive(const std::filesystem::path& archive, const ExtractOptions& options);

struct TestOptions {
    std::function<void(const ProgressEvent&)> progress;
    std::atomic_bool* cancel = nullptr;
    // See ExtractOptions::strict_checksums.
    bool strict_checksums = false;
    // See ExtractOptions::resources.
    ResourceLimits resources{};
};

// Summary of one integrity check (`t`).
struct TestReport {
    // Blocks decoded whose payload checksum was verified (or that carry no
    // checksum at all).
    std::uint64_t blocks_checked = 0;
    // Blocks with BLKF_CHECKSUM whose algorithm is not implemented in this
    // build: they were decoded to validate the codec, but not checksummed.
    std::uint64_t blocks_unverified = 0;
    // Uncompressed bytes of blocks_checked.
    std::uint64_t bytes_checked = 0;
    // False when at least one block could not be verified.
    bool checksums_complete = true;
    // rANS backend counters (RansBackend::take_metrics() after the run). The
    // CPU backend reports its frames too; a GPU adapter additionally fills the
    // transfer and kernel times and counts accelerated calls.
    std::uint64_t rans_calls = 0;
    std::uint64_t rans_accelerated_calls = 0;
    std::uint64_t rans_frames = 0;
    std::uint64_t rans_raw_bytes = 0;
    std::uint64_t rans_h2d_ns = 0;
    std::uint64_t rans_kernel_ns = 0;
    std::uint64_t rans_d2h_ns = 0;
    std::string rans_backend;  // RansBackend::name()
    // DGLZ2 block backend counters (BlockBackend::take_metrics()). The CPU
    // backend reports its blocks too; a GPU adapter counts the blocks that ran
    // on the device.
    std::uint64_t dglz2_accelerated_blocks = 0;
    std::uint64_t dglz2_raw_bytes = 0;
    std::string dglz2_backend;  // BlockBackend::name()
    // Resolved VRAM budget of the operation (0 when running on the CPU).
    std::uint64_t vram_budget_bytes = 0;
};

// Decompresses every block and verifies its checksum (verification level `t`:
// structures plus every decodable payload). A mismatch is reported with the
// block index in the message. Unsupported checksum algorithms are counted in
// the report unless options.strict_checksums turns them into kUnsupportedEntry.
[[nodiscard]] Result<TestReport> test_archive_report(const std::filesystem::path& archive,
                                                     const TestOptions& options = {});

// Convenience wrapper around test_archive_report() for callers that only need
// pass/fail.
[[nodiscard]] Result<void> test_archive(const std::filesystem::path& archive,
                                       const TestOptions& options = {});

// One entry of the TOC codec table.
struct CodecSummary {
    std::uint16_t codec_id = 0;
    std::string name;              // UTF-8
    std::vector<std::byte> params;  // opaque codec parameters
    // First parameter byte when present: DGLZ stores its parameter version
    // there (docs/DGLZ.md §3). 0 for codecs without versioned parameters.
    std::uint8_t version = 0;
};

// Metadata gathered from the header, footer, META, TOC and block index.
// Size totals are computed from the entries and blocks (the header fields are
// only hints and may be sentinels in streamed archives).
struct ArchiveInfo {
    std::uint16_t format_version = 0;
    std::uint16_t min_reader_version = 0;
    std::optional<std::string> creator_name;
    std::optional<std::string> creator_version;
    std::optional<std::string> compression_mode;
    std::optional<std::uint8_t> os;  // 0 unknown, 1 Windows, 2 POSIX
    std::optional<std::int64_t> created_ns;
    std::uint64_t block_count = 0;
    std::uint64_t entry_count = 0;
    std::uint64_t file_count = 0;
    std::uint64_t dir_count = 0;
    std::uint64_t other_count = 0;          // symlinks, hardlinks, special files
    std::uint64_t total_size_original = 0;  // sum of file SIZE
    std::uint64_t total_size_payload = 0;   // sum of block compressed sizes
    bool solid = false;
    bool streamed = false;
    std::uint32_t block_alignment = 0;
    std::uint32_t default_block_size = 0;
    std::vector<CodecSummary> codecs;
};

// Opens the archive and collects the metadata above. Block payloads are not
// decompressed.
[[nodiscard]] Result<ArchiveInfo> inspect_archive(const std::filesystem::path& archive);

}  // namespace digamma::core
