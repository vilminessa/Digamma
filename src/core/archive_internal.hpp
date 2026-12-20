#pragma once

// Internal archive plumbing shared by the writer, the reader and extraction.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "digamma/codec/dglz/dglz.hpp"
#include "digamma/codec/dglz/params.hpp"
#include "digamma/core/errors.hpp"
#include "digamma/core/progress.hpp"
#include "digamma/format/block.hpp"
#include "digamma/format/file_header.hpp"
#include "digamma/format/footer.hpp"
#include "digamma/format/metadata.hpp"
#include "digamma/format/toc.hpp"

namespace digamma::core::detail {

// An archive opened for random access. The file stays on disk; chunks and
// blocks are read on demand through `stream`.
struct OpenedArchive {
    std::ifstream stream;
    std::uint64_t file_size = 0;
    format::FileHeader header;
    format::Footer footer;
    format::Toc toc;
    std::vector<format::BlockIndexEntry> blocks;
    format::MetaInfo meta;
    bool has_meta = false;
    // DGLZ decoder settings taken from the TOC codec table (FORMAT.md §8.3).
    // Without a table entry these are the DGLZ v1 defaults.
    codec::dglz::CodecParams dglz_params;
    codec::dglz::Config dglz_config;
    bool has_dglz_params = false;
    // Per block: false when BLKF_CHECKSUM is set but checksum_alg is not
    // implemented in this build (algorithms 2..4 are reserved in v1).
    std::vector<bool> checksum_supported;
};

// Validates the header, locates the footer, decodes META (if present), TOC,
// BLKX and verifies that every BLKX record matches its BLK header. Block
// payloads are only checksummed when they are loaded (load_block).
[[nodiscard]] Result<OpenedArchive> open_archive(const std::filesystem::path& path);

// Reads, decompresses (STORE / DGLZ) and checksums one block. The checksum is
// verified against the BLKX record when BLKF_CHECKSUM is set and the
// algorithm is CRC32C.
[[nodiscard]] Result<std::vector<std::byte>> load_block(OpenedArchive& archive, std::uint64_t index);

// Full path of every TOC entry, built from PARENT chains (pre-order).
[[nodiscard]] std::vector<std::string> entry_paths(const format::Toc& toc);

// Absolute timestamp: time_base + MTIME with saturation.
[[nodiscard]] std::int64_t absolute_mtime(const format::Toc& toc, const format::TocEntry& entry) noexcept;

// True when the caller flips the cancellation flag.
[[nodiscard]] inline bool is_cancelled(const std::atomic_bool* cancel) noexcept {
    return cancel != nullptr && cancel->load(std::memory_order_relaxed);
}

// Invokes the progress sink when one is installed. Callbacks must not throw.
inline void report_progress(const std::function<void(const ProgressEvent&)>& progress,
                            const ProgressEvent& event) {
    if (progress) {
        progress(event);
    }
}

// Unique suffix for temporary files (process-wide counter + steady clock).
inline std::string unique_suffix() {
    static std::atomic<std::uint64_t> counter{0};
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    return std::to_string(ticks) + '-' + std::to_string(counter.fetch_add(1));
}

// Removes a partially written file unless release() was called.
class TempFileGuard {
public:
    explicit TempFileGuard(std::filesystem::path path) : path_(std::move(path)) {}
    ~TempFileGuard() {
        if (active_) {
            std::error_code error;
            std::filesystem::remove(path_, error);
        }
    }

    TempFileGuard(const TempFileGuard&) = delete;
    TempFileGuard& operator=(const TempFileGuard&) = delete;

    void release() noexcept { active_ = false; }

private:
    std::filesystem::path path_;
    bool active_ = true;
};

}  // namespace digamma::core::detail
