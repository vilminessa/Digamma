#pragma once

// Internal archive plumbing shared by the writer, the reader and extraction.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "digamma/core/errors.hpp"
#include "digamma/core/progress.hpp"
#include "digamma/format/block.hpp"
#include "digamma/format/file_header.hpp"
#include "digamma/format/footer.hpp"
#include "digamma/format/metadata.hpp"
#include "digamma/format/reader.hpp"
#include "digamma/format/toc.hpp"
#include "codec_registry.hpp"

namespace digamma::core::detail {

// An archive opened for random access. The shared format reader owns the byte
// source (the file stays on disk); chunks and blocks are read on demand.
struct OpenedArchive {
    format::ArchiveReader reader;
    format::FileHeader header;
    format::Footer footer;
    format::Toc toc;
    std::vector<format::BlockIndexEntry> blocks;
    format::MetaInfo meta;
    bool has_meta = false;
    // Codec parameters from the TOC codec table (FORMAT.md §8.3); decoding
    // dispatches through the codec registry.
    CodecTable codec_table;
    // Resource context for the codec adapters (rANS backend of this
    // operation; empty for CPU-only work).
    CodecContext codec_context;
    // Per block: false when BLKF_CHECKSUM is set but checksum_alg is not
    // implemented in this build (algorithms 2..4 are reserved in v1).
    std::vector<bool> checksum_supported;
    // format::ArchiveReader is not thread-safe (one seekable byte source).
    // Every read through it must hold this mutex; decompression happens
    // outside it, so parallel decoders only serialise the actual I/O.
    std::shared_ptr<std::mutex> read_mutex = std::make_shared<std::mutex>();
};

// Validates the header, locates the footer, decodes the TOC (which carries the
// codec table), META (when present), BLKX and verifies that every BLKX record
// matches its BLK header. `context` is stored on the archive and used for every
// later chunk/block decode. Block payloads are only decoded and checksummed
// when they are loaded (load_block).
[[nodiscard]] Result<OpenedArchive> open_archive(const std::filesystem::path& path,
                                                 const CodecContext& context = {});

// Reads, decompresses (through the codec registry: STORE / DGLZ / ...) and
// checksums one block. The checksum is verified against the BLKX record when
// BLKF_CHECKSUM is set and the algorithm is CRC32C.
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
