#pragma once

// Internal planning primitives for codecs that need per-file block boundaries.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <istream>
#include <limits>
#include <new>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "digamma/core/errors.hpp"

namespace digamma::core::detail {

inline constexpr std::uint64_t kMaxPlannedBlockSize = 256ULL * 1024 * 1024;
// Bounded disk-spool default that still accommodates the 354,459,283-byte PNG2 corpus.
inline constexpr std::uint64_t kMaxSourceSnapshotSize = 512ULL * 1024 * 1024;

// POSIX temp-root policy: accept an owner-private root or a sticky root owned
// by root or this process's effective user.
[[nodiscard]] bool is_trusted_snapshot_root(std::uint64_t owner,
                                            std::uint64_t effective_owner,
                                            bool writable_by_group_or_other,
                                            bool sticky) noexcept;

// A byte range in one source file. Ranges are expressed in the original file's
// coordinate space, even when packing reads from a SourceSnapshot spool.
struct SourceRange {
    std::size_t file_index = 0;
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
};

inline constexpr std::size_t kPlannedReadChunkSize = 64 * 1024;

struct NoopPlannedReadObserver {
    void operator()(std::size_t) const noexcept {}
};

// Reads a complete planned range before handing it to the block writer. The
// observer is an internal seam for deterministic cancellation tests; normal
// callers use the no-op observer and the same fixed-size stream reads.
template <typename Commit, typename ChunkObserver = NoopPlannedReadObserver>
[[nodiscard]] Result<void> read_and_commit_planned_range(
    std::istream& input, const SourceRange& range, const std::atomic_bool* cancel,
    Commit&& commit, ChunkObserver&& on_chunk = {}) try {
    if (range.length > std::numeric_limits<std::size_t>::max()) {
        return {CoreError::kTooLarge, "planned range exceeds addressable memory"};
    }

    std::vector<std::byte> raw(static_cast<std::size_t>(range.length));
    input.clear();
    input.seekg(static_cast<std::streamoff>(range.offset), std::ios::beg);
    for (std::size_t read_offset = 0; read_offset < raw.size();) {
        if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
            return {CoreError::kInterrupted, "archive creation cancelled"};
        }
        const std::size_t chunk_size =
            std::min(kPlannedReadChunkSize, raw.size() - read_offset);
        input.read(reinterpret_cast<char*>(raw.data() + read_offset),
                   static_cast<std::streamsize>(chunk_size));
        if (input.gcount() != static_cast<std::streamsize>(chunk_size)) {
            return {CoreError::kIoError, "short read from the stable PNG snapshot"};
        }
        read_offset += chunk_size;
        on_chunk(chunk_size);
    }
    if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
        return {CoreError::kInterrupted, "archive creation cancelled"};
    }
    return std::forward<Commit>(commit)(std::span<const std::byte>(raw));
} catch (const std::bad_alloc&) {
    return {CoreError::kOutOfMemory};
}

struct PlannedBlock {
    // Kept in packing order. The planner owns the meaning of this data; core
    // neither interprets it nor writes it to the archive.
    std::vector<SourceRange> ranges;
    std::vector<std::byte> context;
    std::vector<std::byte> alternate_context;
};

struct FileBlockPlan {
    std::vector<std::uint64_t> file_sizes;
    std::vector<PlannedBlock> blocks;
};

// Verifies block limits and that the ordered ranges partition every source file
// exactly once, with no gaps, overlap, or out-of-order ranges.
[[nodiscard]] Result<void> validate_file_block_plan(const FileBlockPlan& plan);

// A stable, disk-backed copy of one input file. Prepasses and later packing can
// read this same spool without retaining an unbounded in-memory duplicate. The
// private spool directory is removed on destruction, including error paths.
class SourceSnapshot {
public:
    SourceSnapshot() = default;
    ~SourceSnapshot();

    SourceSnapshot(SourceSnapshot&& other) noexcept;
    SourceSnapshot& operator=(SourceSnapshot&& other) noexcept;
    SourceSnapshot(const SourceSnapshot&) = delete;
    SourceSnapshot& operator=(const SourceSnapshot&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
    [[nodiscard]] std::uint64_t size() const noexcept { return size_; }

private:
    friend Result<SourceSnapshot> snapshot_source_file(const std::filesystem::path&,
                                                       const std::atomic_bool*,
                                                       std::uint64_t);

    void reset() noexcept;

    std::filesystem::path directory_;
    std::filesystem::path path_;
    std::uint64_t size_ = 0;
#ifdef _WIN32
    std::intptr_t directory_handle_ = -1;
#else
    int root_descriptor_ = -1;
    int directory_descriptor_ = -1;
    int file_descriptor_ = -1;
    std::string directory_name_;
#endif
};

// MEDIA's source-file planner returns this adapter so later writer integration
// can forward each PlannedBlock::context to the matching independent payload
// encoder. If PNG transform planning falls back, file_blocks still partitions
// the source in bounded ordinary STORE/DGLZ2 ranges.
struct PngSourcePlan {
    bool media_png_transform = false;
    FileBlockPlan file_blocks;
};

// Copies the input to a temporary disk spool using a fixed-size buffer. The
// returned byte count is the actual snapshot size; cancellation and all I/O
// failures clean up the partially written spool.
[[nodiscard]] Result<SourceSnapshot> snapshot_source_file(
    const std::filesystem::path& source, const std::atomic_bool* cancel = nullptr,
    std::uint64_t max_size = kMaxSourceSnapshotSize);

[[nodiscard]] Result<PngSourcePlan> plan_png_source_file(
    const SourceSnapshot& snapshot, std::uint64_t block_target = kMaxPlannedBlockSize,
    const std::atomic_bool* cancel = nullptr);

}  // namespace digamma::core::detail
