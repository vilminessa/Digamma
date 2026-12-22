#include "digamma/core/reader.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "digamma/format/toc.hpp"
#include "digamma/fs/file_io.hpp"
#include "digamma/fs/path.hpp"
#include "digamma/fs/walk.hpp"
#include "accel.hpp"
#include "archive_internal.hpp"
#include "error_map.hpp"
#include "path_stat.hpp"
#include "path_util.hpp"

namespace digamma::core {
namespace {

using detail::io_status;
using detail::OpenedArchive;

// Supplies decompressed blocks to the extraction loop. get() returns a span
// valid until the next get(); loaded_new() reports whether the block was
// produced for the first time (ordered progress).
class BlockSource {
public:
    virtual ~BlockSource() = default;
    virtual Result<std::span<const std::byte>> get(std::uint64_t index) = 0;
    [[nodiscard]] virtual bool loaded_new() const noexcept = 0;
};

// Sequential path (default): one decompressed block kept in memory. Archives
// are read mostly sequentially, so one slot serves multi-block files.
class SequentialBlockSource final : public BlockSource {
public:
    explicit SequentialBlockSource(OpenedArchive& archive) : archive_(archive) {}

    Result<std::span<const std::byte>> get(std::uint64_t index) override {
        loaded_new_ = false;
        if (cached_ && *cached_ == index) {
            return std::span<const std::byte>(data_);
        }
        Result<std::vector<std::byte>> loaded = detail::load_block(archive_, index);
        if (!loaded.ok()) {
            return loaded.status();
        }
        data_ = std::move(loaded.value());
        cached_ = index;
        loaded_new_ = true;
        return std::span<const std::byte>(data_);
    }

    [[nodiscard]] bool loaded_new() const noexcept override { return loaded_new_; }

private:
    OpenedArchive& archive_;
    std::optional<std::uint64_t> cached_;
    std::vector<std::byte> data_;
    bool loaded_new_ = false;
};

// Parallel path: a pool of decode workers fills an LRU cache bounded by bytes;
// the extraction loop consumes blocks in order and waits only for the block it
// needs next. A failure is stored per block and surfaced when the loop reaches
// that block, so the first reported error is the lowest block index. All
// access to OpenedArchive goes through the pool (load_block serialises the
// underlying format reader I/O).
class ParallelBlockSource final : public BlockSource {
public:
    ParallelBlockSource(OpenedArchive& archive, int threads, std::atomic_bool* cancel)
        : archive_(archive), cancel_(cancel) {
        const std::size_t workers = static_cast<std::size_t>(threads > 1 ? threads : 1);
        slots_ = workers + 1;
        std::size_t largest = 0;
        for (const format::BlockIndexEntry& block : archive.blocks) {
            largest = std::max<std::size_t>(largest, block.uncompressed_size);
        }
        max_bytes_ = std::max<std::size_t>(largest, 1) * slots_;
        reported_.assign(archive.blocks.size(), false);
        try {
            workers_.reserve(workers);
            for (std::size_t index = 0; index < workers; ++index) {
                workers_.emplace_back([this] { worker_loop(); });
            }
        } catch (const std::system_error&) {
            {
                std::lock_guard lock(mutex_);
                stop_ = true;
                stop_status_ = {CoreError::kIoError, "cannot start the decode threads"};
            }
            cv_.notify_all();
            join();
            startup_status_ = {CoreError::kIoError, "cannot start the decode threads"};
        }
    }

    ~ParallelBlockSource() override {
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        join();
    }

    ParallelBlockSource(const ParallelBlockSource&) = delete;
    ParallelBlockSource& operator=(const ParallelBlockSource&) = delete;

    Result<std::span<const std::byte>> get(std::uint64_t index) override {
        loaded_new_ = false;
        std::unique_lock lock(mutex_);
        if (!startup_status_.ok()) {
            return startup_status_;
        }
        if (const auto hit = cache_.find(index); hit != cache_.end()) {
            touch(hit);
            last_ = hit->second.data;
            // A prefetched block is already cached: still count its first
            // delivery for ordered progress.
            if (index < reported_.size() && !reported_[index]) {
                reported_[index] = true;
                loaded_new_ = true;
            }
            return std::span<const std::byte>(*last_);
        }
        if (const auto failed = errors_.find(index); failed != errors_.end()) {
            return failed->second;
        }
        request(index);
        prefetch(index);
        cv_.wait(lock, [this, index] {
            return stop_ || detail::is_cancelled(cancel_) || cache_.count(index) != 0 ||
                   errors_.count(index) != 0;
        });
        // The lowest pending error wins over a later cancellation.
        if (const auto failed = errors_.find(index); failed != errors_.end()) {
            return failed->second;
        }
        if (detail::is_cancelled(cancel_)) {
            stop_ = true;
            stop_status_ = {CoreError::kInterrupted, "extraction cancelled"};
        }
        if (stop_) {
            return stop_status_;
        }
        const auto hit = cache_.find(index);
        touch(hit);
        last_ = hit->second.data;
        if (index < reported_.size() && !reported_[index]) {
            reported_[index] = true;
            loaded_new_ = true;
        }
        return std::span<const std::byte>(*last_);
    }

    [[nodiscard]] bool loaded_new() const noexcept override { return loaded_new_; }

private:
    struct Entry {
        std::shared_ptr<const std::vector<std::byte>> data;
        std::list<std::uint64_t>::iterator position;
    };

    void request(std::uint64_t index) {
        if (requested_.count(index) != 0) {
            return;
        }
        requested_.insert(index);
        queue_.push_back(index);
        cv_.notify_one();
    }

    // Keeps the next `slots_` blocks after `index` in flight.
    void prefetch(std::uint64_t index) {
        const std::uint64_t end = index + slots_;
        while (next_prefetch_ <= end && next_prefetch_ < archive_.blocks.size()) {
            request(next_prefetch_);
            ++next_prefetch_;
        }
    }

    void touch(std::map<std::uint64_t, Entry>::iterator hit) {
        lru_.splice(lru_.begin(), lru_, hit->second.position);
    }

    // Inserts a decoded block, evicting least-recently-used entries while the
    // byte budget would be exceeded. Blocks still held by the caller stay
    // alive through shared_ptr even after eviction.
    void insert(std::uint64_t index, std::vector<std::byte> data) {
        const std::size_t size = data.size();
        while (bytes_ + size > max_bytes_ && !lru_.empty()) {
            const std::uint64_t victim = lru_.back();
            lru_.pop_back();
            const auto it = cache_.find(victim);
            if (it != cache_.end()) {
                bytes_ -= it->second.data->size();
                requested_.erase(victim);  // may be requested again later
                cache_.erase(it);
            }
        }
        std::shared_ptr<const std::vector<std::byte>> shared =
            std::make_shared<const std::vector<std::byte>>(std::move(data));
        lru_.push_front(index);
        bytes_ += size;
        cache_.insert_or_assign(index, Entry{std::move(shared), lru_.begin()});
    }

    void worker_loop() {
        for (;;) {
            std::uint64_t index = 0;
            {
                std::unique_lock lock(mutex_);
                cv_.wait(lock, [this] { return stop_ || !queue_.empty(); });
                if (stop_) {
                    return;
                }
                index = queue_.front();
                queue_.pop_front();
            }

            if (detail::is_cancelled(cancel_)) {
                std::lock_guard lock(mutex_);
                stop_ = true;
                stop_status_ = {CoreError::kInterrupted, "extraction cancelled"};
                cv_.notify_all();
                return;
            }

            Result<std::vector<std::byte>> block = detail::load_block(archive_, index);
            {
                std::lock_guard lock(mutex_);
                try {
                    if (!block.ok()) {
                        errors_.insert_or_assign(index, block.status());
                    } else {
                        insert(index, std::move(block.value()));
                    }
                    requested_.erase(index);
                } catch (const std::bad_alloc&) {
                    stop_ = true;
                    stop_status_ = {CoreError::kOutOfMemory};
                }
            }
            cv_.notify_all();
        }
    }

    void join() {
        for (std::thread& worker : workers_) {
            if (worker.joinable()) {
                worker.join();
            }
        }
        workers_.clear();
    }

    OpenedArchive& archive_;
    std::atomic_bool* cancel_ = nullptr;

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::uint64_t> queue_;
    std::set<std::uint64_t> requested_;
    std::map<std::uint64_t, Entry> cache_;
    std::list<std::uint64_t> lru_;
    std::map<std::uint64_t, Status> errors_;
    std::shared_ptr<const std::vector<std::byte>> last_;
    std::size_t bytes_ = 0;
    std::size_t max_bytes_ = 0;
    std::size_t slots_ = 2;
    std::uint64_t next_prefetch_ = 0;
    bool stop_ = false;
    Status stop_status_;
    Status startup_status_;
    bool loaded_new_ = false;

    // Main thread only: per-block first-delivery flags for progress.
    std::vector<bool> reported_;
    std::vector<std::thread> workers_;
};

bool matches_any(const std::vector<std::string>& patterns, const std::string& path) {
    for (const std::string& pattern : patterns) {
        if (fs::wildcard_match(pattern, path)) {
            return true;
        }
    }
    return false;
}

bool selected(const std::string& path, const ExtractOptions& options) {
    if (matches_any(options.excludes, path)) {
        return false;  // exclude wins over include
    }
    if (!options.includes.empty() && !matches_any(options.includes, path)) {
        return false;
    }
    return true;
}

std::string base_name(const std::string& path) {
    const std::size_t slash = path.rfind('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

// "name.ext" -> "name (1).ext", "name" -> "name (1)", ".hidden" -> ".hidden (1)".
std::optional<std::string> unique_name(const std::string& utf8_path) {
    const std::size_t slash = utf8_path.rfind('/');
    const std::string directory =
        slash == std::string::npos ? std::string() : utf8_path.substr(0, slash + 1);
    const std::string name = slash == std::string::npos ? utf8_path : utf8_path.substr(slash + 1);
    const std::size_t dot = name.rfind('.');
    const bool has_extension = dot != std::string::npos && dot != 0;
    const std::string stem = has_extension ? name.substr(0, dot) : name;
    const std::string extension = has_extension ? name.substr(dot) : std::string();

    for (std::uint32_t counter = 1; counter < 100000; ++counter) {
        const std::string candidate =
            directory + stem + " (" + std::to_string(counter) + ")" + extension;
        std::error_code error;
        if (!std::filesystem::exists(detail::path_from_utf8(candidate), error)) {
            return candidate;
        }
    }
    return std::nullopt;
}

std::string describe_kind(fs::RelativePathKind kind) {
    switch (kind) {
        case fs::RelativePathKind::kOk:
            return "ok";
        case fs::RelativePathKind::kEmpty:
            return "empty segment";
        case fs::RelativePathKind::kAbsolute:
            return "absolute path";
        case fs::RelativePathKind::kDrive:
            return "drive-letter path";
        case fs::RelativePathKind::kUnc:
            return "UNC path";
        case fs::RelativePathKind::kDotdot:
            return "'..' segment";
        case fs::RelativePathKind::kReserved:
            return "reserved device name";
        case fs::RelativePathKind::kTrailingDot:
            return "segment ending with '.'";
        case fs::RelativePathKind::kTrailingSpace:
            return "segment ending with a space";
        case fs::RelativePathKind::kInvalidChar:
            return "character invalid on Windows";
    }
    return "unknown";
}

// Rejects paths whose existing parent components are symbolic links: writing
// through them could leave out_dir even though the relative path itself is
// clean.
Result<void> check_ancestors(const std::filesystem::path& base, const std::filesystem::path& relative) {
    std::filesystem::path current = base;
    for (const std::filesystem::path& part : relative.parent_path()) {
        current /= part;
        std::error_code error;
        const std::filesystem::file_status status = std::filesystem::symlink_status(current, error);
        if (!error && std::filesystem::is_symlink(status)) {
            return {CoreError::kUnsafePath,
                    "extraction path goes through a symbolic link: '" + detail::path_to_utf8(current) + "'"};
        }
    }
    return {};
}

Result<void> ensure_parent_directories(const std::filesystem::path& path) {
    const std::filesystem::path parent = path.parent_path();
    if (parent.empty()) {
        return {};
    }
    std::error_code error;
    std::filesystem::create_directories(parent, error);
    if (!std::filesystem::is_directory(parent)) {
        return {CoreError::kIoError, "cannot create directory '" + detail::path_to_utf8(parent) + "'"};
    }
    return {};
}

// Monotonic progress counters for one extraction.
class ProgressReporter {
public:
    ProgressReporter(const ExtractOptions& options, std::uint64_t entries_total,
                     std::uint64_t bytes_total)
        : options_(options), entries_total_(entries_total), bytes_total_(bytes_total) {}

    void block(std::uint64_t index) {
        // Progress is ordered: a late event for an earlier block (a hardlink
        // pointing back, an out-of-order extent) never moves the counter back.
        if (reported_block_ && index <= block_index_) {
            return;
        }
        block_index_ = index;
        reported_block_ = true;
        emit();
    }

    void add_bytes(std::uint64_t count) noexcept { bytes_done_ += count; }

    void entry_done() {
        ++entries_done_;
        emit();
    }

    void final_event() {
        entries_done_ = entries_total_;
        emit();
    }

private:
    void emit() {
        ProgressEvent event;
        event.phase = ProgressPhase::kExtract;
        event.entries_done = entries_done_;
        event.entries_total = entries_total_;
        event.bytes_done = bytes_done_;
        event.bytes_total = bytes_total_;
        event.block_index = block_index_;
        detail::report_progress(options_.progress, event);
    }

    const ExtractOptions& options_;
    std::uint64_t entries_total_ = 0;
    std::uint64_t bytes_total_ = 0;
    std::uint64_t entries_done_ = 0;
    std::uint64_t bytes_done_ = 0;
    std::uint64_t block_index_ = 0;
    bool reported_block_ = false;
};

}  // namespace

Result<void> extract_archive(const std::filesystem::path& archive_path, const ExtractOptions& options)
try {
    // Resource limits for the whole operation; the rANS backend they resolve
    // to is handed to the codec registry for every block decode.
    const std::unique_ptr<ResourceBackend> resource_backend = make_resource_backend();
    const Result<ResourceScope, ResourceError> resource_scope =
        ResourceScope::begin(options.resources, *resource_backend);
    if (!resource_scope.ok()) {
        return detail::resource_status(resource_scope.error());
    }
    const std::unique_ptr<codec::dglz::RansBackend> rans_backend =
        detail::make_rans_backend(resource_scope.value().snapshot());
    const std::unique_ptr<codec::dglz2::BlockBackend> dglz2_backend =
        detail::make_dglz2_backend(resource_scope.value().snapshot());
    const detail::CodecContext codec_context{rans_backend.get(), dglz2_backend.get()};

    Result<OpenedArchive> opened = detail::open_archive(archive_path, codec_context);
    if (!opened.ok()) {
        return opened.status();
    }
    OpenedArchive& archive = opened.value();

    {
        std::error_code error;
        std::filesystem::create_directories(options.out_dir, error);
        if (!std::filesystem::is_directory(options.out_dir)) {
            return {CoreError::kIoError,
                    "cannot create output directory '" + detail::path_to_utf8(options.out_dir) + "'"};
        }
    }

    const std::vector<std::string> paths = detail::entry_paths(archive.toc);
    std::uint64_t bytes_total = 0;
    for (const format::TocEntry& entry : archive.toc.entries) {
        if (entry.type == format::EntryType::kFile && entry.size) {
            bytes_total += *entry.size;
        }
    }

    std::unique_ptr<BlockSource> cache;
    if (options.threads > 1) {
        cache = std::make_unique<ParallelBlockSource>(archive, options.threads, options.cancel);
    } else {
        cache = std::make_unique<SequentialBlockSource>(archive);
    }
    ProgressReporter progress(options, archive.toc.entries.size(), bytes_total);
    std::vector<std::pair<std::filesystem::path, std::int64_t>> directory_times;
    std::vector<std::string> skipped;
    std::vector<std::uint64_t> unverified_blocks;
    std::vector<bool> unverified_seen(archive.blocks.size(), false);

    for (std::size_t index = 0; index < archive.toc.entries.size(); ++index) {
        if (detail::is_cancelled(options.cancel)) {
            return {CoreError::kInterrupted, "extraction cancelled"};
        }

        const format::TocEntry& entry = archive.toc.entries[index];
        const std::string& entry_path = paths[index];
        if (!selected(entry_path, options)) {
            progress.entry_done();
            continue;
        }

        const std::string relative = options.strip_paths ? base_name(entry_path) : entry_path;
        const fs::RelativePathKind kind = fs::classify_relative_path(relative);
        if (kind != fs::RelativePathKind::kOk) {
            return {CoreError::kUnsafePath,
                    "refusing to extract '" + relative + "': " + describe_kind(kind)};
        }
        const std::filesystem::path relative_path = detail::path_from_utf8(relative);
        const std::filesystem::path target = options.out_dir / relative_path;

        if (const Result<void> ancestors = check_ancestors(options.out_dir, relative_path);
            !ancestors.ok()) {
            return ancestors;
        }

        switch (entry.type) {
            case format::EntryType::kDir: {
                if (options.strip_paths) {
                    progress.entry_done();  // flat mode has no directories
                    break;
                }
                std::error_code error;
                const std::filesystem::file_status leaf = std::filesystem::symlink_status(target, error);
                const bool exists = !error && std::filesystem::exists(leaf);
                const bool real_dir =
                    !error && std::filesystem::is_directory(leaf) && !std::filesystem::is_symlink(leaf);
                if (exists && !real_dir) {
                    switch (options.overwrite) {
                        case OverwriteMode::kSkip: {
                            skipped.push_back(relative);
                            progress.entry_done();
                            continue;
                        }
                        case OverwriteMode::kAll: {
                            std::error_code remove_error;
                            std::filesystem::remove(target, remove_error);
                            if (remove_error) {
                                return {CoreError::kIoError,
                                        "cannot remove '" + detail::path_to_utf8(target) + "': " +
                                            remove_error.message()};
                            }
                            break;
                        }
                        default:
                            return {CoreError::kExists, "destination exists: '" + relative + "'"};
                    }
                }
                std::filesystem::create_directories(target, error);
                if (!std::filesystem::is_directory(target)) {
                    return {CoreError::kIoError,
                            "cannot create directory '" + detail::path_to_utf8(target) + "'"};
                }
                if (entry.mtime) {
                    directory_times.emplace_back(target, detail::absolute_mtime(archive.toc, entry));
                }
                progress.entry_done();
                break;
            }
            case format::EntryType::kFile: {
                if (!options.strip_paths) {
                    if (const Result<void> parents = ensure_parent_directories(target);
                        !parents.ok()) {
                        return parents;
                    }
                }

                std::error_code error;
                const std::filesystem::file_status leaf = std::filesystem::symlink_status(target, error);
                const bool exists = !error && std::filesystem::exists(leaf);
                const bool is_directory = exists && std::filesystem::is_directory(leaf);

                std::string final_utf8 = detail::path_to_utf8(target);
                switch (options.overwrite) {
                    case OverwriteMode::kNone:
                        if (exists) {
                            return {CoreError::kExists, "destination exists: '" + relative + "'"};
                        }
                        break;
                    case OverwriteMode::kSkip:
                        if (exists) {
                            skipped.push_back(relative);
                            progress.entry_done();
                            continue;
                        }
                        break;
                    case OverwriteMode::kAll:
                        if (is_directory) {
                            return {CoreError::kExists, "destination is a directory: '" + relative + "'"};
                        }
                        break;
                    case OverwriteMode::kRename:
                        if (exists) {
                            const std::optional<std::string> renamed = unique_name(final_utf8);
                            if (!renamed) {
                                return {CoreError::kExists, "no free name for '" + relative + "'"};
                            }
                            final_utf8 = *renamed;
                        }
                        break;
                    case OverwriteMode::kRenameNew:
                        if (exists) {
                            const std::optional<std::string> renamed = unique_name(final_utf8);
                            if (!renamed) {
                                return {CoreError::kExists, "no free name for '" + relative + "'"};
                            }
                            std::error_code rename_error;
                            std::filesystem::rename(target, detail::path_from_utf8(*renamed),
                                                    rename_error);
                            if (rename_error) {
                                return {CoreError::kIoError,
                                        "cannot rename '" + relative + "': " + rename_error.message()};
                            }
                        }
                        break;
                }

                // Always write to a temporary file in the destination
                // directory, then publish it atomically: errors and
                // cancellation never leave a partial file behind.
                const std::string temp_utf8 = final_utf8 + ".dgm-tmp-" + detail::unique_suffix();
                detail::TempFileGuard temp_guard(detail::path_from_utf8(temp_utf8));
                {
                    fs::IoStatus io;
                    fs::FileHandle output = fs::FileHandle::open_for_write(temp_utf8, io);
                    if (!io.ok()) {
                        return io_status(io, "create '" + temp_utf8 + "'");
                    }
                    std::uint64_t written = 0;
                    if (entry.extents) {
                        for (const format::Extent& extent : *entry.extents) {
                            if (!archive.checksum_supported[static_cast<std::size_t>(extent.block)]) {
                                const std::string algorithm = std::to_string(
                                    archive.blocks[static_cast<std::size_t>(extent.block)].checksum_alg);
                                if (options.strict_checksums) {
                                    return {CoreError::kUnsupportedEntry,
                                            "block " + std::to_string(extent.block) + ": checksum algorithm " +
                                                algorithm + " is not supported"};
                                }
                                if (!unverified_seen[static_cast<std::size_t>(extent.block)]) {
                                    unverified_seen[static_cast<std::size_t>(extent.block)] = true;
                                    unverified_blocks.push_back(extent.block);
                                }
                            }
                            const Result<std::span<const std::byte>> block = cache->get(extent.block);
                            if (!block.ok()) {
                                return block.status();
                            }
                            if (cache->loaded_new()) {
                                progress.block(extent.block);
                                if (detail::is_cancelled(options.cancel)) {
                                    return {CoreError::kInterrupted, "extraction cancelled"};
                                }
                            }
                            const std::span<const std::byte> piece =
                                block.value().subspan(static_cast<std::size_t>(extent.offset_in_block),
                                                      static_cast<std::size_t>(extent.length));
                            if (piece.size() != extent.length) {
                                return {CoreError::kFormatError,
                                        "extent outside block " + std::to_string(extent.block)};
                            }
                            const std::size_t stored = output.write(piece, io);
                            if (!io.ok()) {
                                return io_status(io, "write '" + temp_utf8 + "'");
                            }
                            if (stored != piece.size()) {
                                return {CoreError::kIoError, "short write to '" + temp_utf8 + "'"};
                            }
                            written += stored;
                            progress.add_bytes(stored);
                        }
                    }
                    if (entry.size && written != *entry.size) {
                        return {CoreError::kFormatError,
                                "extracted size mismatch for '" + relative + "'"};
                    }
                }

                const fs::IoStatus replaced = fs::atomic_replace(temp_utf8, final_utf8);
                if (!replaced.ok()) {
                    return io_status(replaced, "replace '" + final_utf8 + "'");
                }
                temp_guard.release();
                if (entry.mtime) {
                    (void)detail::set_mtime_ns(final_utf8, detail::absolute_mtime(archive.toc, entry));
                }
                progress.entry_done();
                break;
            }
            default:
                return {CoreError::kUnsupportedEntry,
                        "entry type " + std::to_string(static_cast<unsigned>(entry.type)) +
                            " is not supported in v1: '" + entry_path + "'"};
        }
    }

    // Children were written after their directories: restore the times from
    // the deepest directory upwards, best effort.
    for (auto item = directory_times.rbegin(); item != directory_times.rend(); ++item) {
        (void)detail::set_mtime_ns(detail::path_to_utf8(item->first), item->second);
    }

    progress.final_event();

    const codec::dglz::RansBackendMetrics metrics = rans_backend->take_metrics();
    const codec::dglz2::BlockMetrics block_metrics = dglz2_backend->take_metrics();

    if (!skipped.empty() || !unverified_blocks.empty()) {
        std::string message;
        constexpr std::size_t kMaxListed = 8;
        if (!skipped.empty()) {
            message = std::to_string(skipped.size()) +
                      (skipped.size() == 1 ? " entry skipped" : " entries skipped") +
                      " (destination exists): ";
            for (std::size_t index = 0; index < skipped.size() && index < kMaxListed; ++index) {
                if (index > 0) {
                    message += ", ";
                }
                message += skipped[index];
            }
            if (skipped.size() > kMaxListed) {
                message += ", ...";
            }
        }
        if (!unverified_blocks.empty()) {
            if (!message.empty()) {
                message += "; ";
            }
            message += std::to_string(unverified_blocks.size()) +
                       (unverified_blocks.size() == 1 ? " block not verified" : " blocks not verified") +
                       " (unsupported checksum algorithm): ";
            for (std::size_t index = 0; index < unverified_blocks.size() && index < kMaxListed; ++index) {
                if (index > 0) {
                    message += ", ";
                }
                message += std::to_string(unverified_blocks[index]);
            }
            if (unverified_blocks.size() > kMaxListed) {
                message += ", ...";
            }
        }
        if (metrics.frames > 0) {
            if (!message.empty()) {
                message += "; ";
            }
            message += "rans: " + std::to_string(metrics.frames) + " frame(s), " +
                       std::to_string(metrics.raw_bytes) + " byte(s)";
            if (metrics.kernel_ns > 0) {
                message += ", " + std::to_string(metrics.accelerated_calls) + " accelerated call(s)";
            }
        }
        if (block_metrics.accelerated_blocks > 0) {
            if (!message.empty()) {
                message += "; ";
            }
            message += "dglz2: " + std::to_string(block_metrics.accelerated_blocks) +
                       " accelerated block(s)";
        }
        return Result<void>(Status(CoreError::kOk, std::move(message)));
    }
    return {};
} catch (const std::bad_alloc&) {
    // The core API reports failures through Status, never exceptions.
    return {CoreError::kOutOfMemory};
}

Result<TestReport> test_archive_report(const std::filesystem::path& archive_path,
                                       const TestOptions& options) try {
    const std::unique_ptr<ResourceBackend> resource_backend = make_resource_backend();
    const Result<ResourceScope, ResourceError> resource_scope =
        ResourceScope::begin(options.resources, *resource_backend);
    if (!resource_scope.ok()) {
        return detail::resource_status(resource_scope.error());
    }
    const std::unique_ptr<codec::dglz::RansBackend> rans_backend =
        detail::make_rans_backend(resource_scope.value().snapshot());
    const std::unique_ptr<codec::dglz2::BlockBackend> dglz2_backend =
        detail::make_dglz2_backend(resource_scope.value().snapshot());
    const detail::CodecContext codec_context{rans_backend.get(), dglz2_backend.get()};

    Result<OpenedArchive> opened = detail::open_archive(archive_path, codec_context);
    if (!opened.ok()) {
        return opened.status();
    }
    OpenedArchive& archive = opened.value();

    std::uint64_t bytes_total = 0;
    for (const format::BlockIndexEntry& block : archive.blocks) {
        bytes_total += block.uncompressed_size;
    }

    TestReport report;
    std::uint64_t bytes_done = 0;
    for (std::uint64_t index = 0; index < archive.blocks.size(); ++index) {
        if (detail::is_cancelled(options.cancel)) {
            return {CoreError::kInterrupted, "integrity check cancelled"};
        }
        const bool supported = archive.checksum_supported[static_cast<std::size_t>(index)];
        if (!supported) {
            ++report.blocks_unverified;
            report.checksums_complete = false;
            if (options.strict_checksums) {
                return {CoreError::kUnsupportedEntry,
                        "block " + std::to_string(index) + ": checksum algorithm " +
                            std::to_string(archive.blocks[static_cast<std::size_t>(index)].checksum_alg) +
                            " is not supported"};
            }
        }
        // Unverified blocks are still decoded: the codec payload itself must
        // be valid even when its checksum cannot be checked.
        const Result<std::vector<std::byte>> block = detail::load_block(archive, index);
        if (!block.ok()) {
            return block.status();
        }
        if (supported) {
            ++report.blocks_checked;
            report.bytes_checked += block.value().size();
        }
        bytes_done += block.value().size();

        ProgressEvent event;
        event.phase = ProgressPhase::kVerify;
        event.entries_done = index + 1;
        event.entries_total = archive.blocks.size();
        event.bytes_done = bytes_done;
        event.bytes_total = bytes_total;
        event.block_index = index;
        detail::report_progress(options.progress, event);
    }

    const codec::dglz::RansBackendMetrics metrics = rans_backend->take_metrics();
    report.rans_calls = metrics.calls;
    report.rans_accelerated_calls = metrics.accelerated_calls;
    report.rans_frames = metrics.frames;
    report.rans_raw_bytes = metrics.raw_bytes;
    report.rans_h2d_ns = metrics.h2d_ns;
    report.rans_kernel_ns = metrics.kernel_ns;
    report.rans_d2h_ns = metrics.d2h_ns;
    report.rans_backend = rans_backend->name();
    const codec::dglz2::BlockMetrics block_metrics = dglz2_backend->take_metrics();
    report.dglz2_accelerated_blocks = block_metrics.accelerated_blocks;
    report.dglz2_raw_bytes = block_metrics.raw_bytes;
    report.dglz2_backend = dglz2_backend->name();
    report.vram_budget_bytes = resource_scope.value().snapshot().pool_budget_bytes;
    return report;
} catch (const std::bad_alloc&) {
    return CoreError::kOutOfMemory;
}

Result<void> test_archive(const std::filesystem::path& archive_path, const TestOptions& options) try {
    const Result<TestReport> report = test_archive_report(archive_path, options);
    if (!report.ok()) {
        return report.status();
    }
    if (!report.value().checksums_complete) {
        return Result<void>(Status(CoreError::kOk,
                                   std::to_string(report.value().blocks_unverified) +
                                       " block(s) not verified (unsupported checksum algorithm)"));
    }
    return {};
} catch (const std::bad_alloc&) {
    return {CoreError::kOutOfMemory};
}

}  // namespace digamma::core
