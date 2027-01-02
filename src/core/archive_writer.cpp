#include "digamma/core/writer.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "digamma/format/block.hpp"
#include "digamma/format/chunk.hpp"
#include "digamma/format/constants.hpp"
#include "digamma/format/file_header.hpp"
#include "digamma/format/footer.hpp"
#include "digamma/format/metadata.hpp"
#include "digamma/format/toc.hpp"
#include "digamma/codec/media/media.hpp"
#include "payload.hpp"
#include "digamma/fs/file_io.hpp"
#include "digamma/fs/path.hpp"
#include "digamma/fs/walk.hpp"
#include "digamma/util/crc32c.hpp"
#include "digamma/version.hpp"
#include "archive_internal.hpp"
#include "codec_registry.hpp"
#include "error_map.hpp"
#include "path_stat.hpp"
#include "path_util.hpp"
#include "writer_plan.hpp"

namespace digamma::core {
namespace {

using detail::codec_status;
using detail::CodecEntry;
using detail::find_codec;
using detail::format_status;
using detail::io_status;
using format::align_up;

static_assert(default_block_alignment == format::kDefaultBlockAlignment,
              "the core default must match the format default");

constexpr std::uint64_t kNoParent = UINT64_MAX;

// ---------------------------------------------------------------------------
// Source tree collected from the input items
// ---------------------------------------------------------------------------

struct SourceNode {
    std::string rel;        // archive path, '/'-separated, includes the item name
    std::string fs_path;    // UTF-8 path on disk
    bool is_dir = false;
    std::uint64_t size = 0;
    std::int64_t mtime_ns = 0;
    std::uint32_t attributes = 0;
    std::uint64_t parent = kNoParent;  // index in the node vector
    std::uint64_t toc_index = 0;
    std::vector<std::uint64_t> children;
};

std::string name_of(std::string_view rel) {
    const std::size_t slash = rel.rfind('/');
    return std::string(slash == std::string_view::npos ? rel : rel.substr(slash + 1));
}

std::string parent_of(std::string_view rel) {
    const std::size_t slash = rel.rfind('/');
    return slash == std::string_view::npos ? std::string() : std::string(rel.substr(0, slash));
}

struct SourceTree {
    std::vector<SourceNode> nodes;
    std::map<std::string, std::uint64_t> by_path;
};

Result<void> add_node(SourceTree& tree, SourceNode node) {
    const auto [position, inserted] = tree.by_path.emplace(node.rel, tree.nodes.size());
    if (!inserted) {
        const SourceNode& previous = tree.nodes[position->second];
        return {CoreError::kDuplicateEntry,
                "duplicate archive path '" + node.rel + "' (from '" + previous.fs_path + "' and '" + node.fs_path + "')"};
    }
    tree.nodes.push_back(std::move(node));
    return {};
}

Result<void> collect_tree(std::span<const std::filesystem::path> items, SourceTree& tree) {
    for (const std::filesystem::path& item : items) {
        std::string utf8 = fs::normalize_separators(detail::path_to_utf8(item));
        while (utf8.size() > 1 && utf8.back() == '/') {
            utf8.pop_back();
        }
        if (utf8.empty()) {
            return {CoreError::kInvalidArgument, "empty input item"};
        }
        const std::string basename = name_of(utf8);
        if (basename.empty() || basename == "." || basename == "..") {
            return {CoreError::kInvalidArgument, "input item has no usable name: '" + utf8 + "'"};
        }

        const detail::PathStat stat = detail::stat_path(utf8);
        if (!stat.exists) {
            return {CoreError::kNotFound, "input not found: '" + utf8 + "'"};
        }
        if (stat.is_symlink) {
            return {CoreError::kUnsupportedEntry, "symbolic links are not supported in v1: '" + utf8 + "'"};
        }

        SourceNode root;
        root.rel = basename;
        root.fs_path = utf8;
        root.is_dir = stat.is_dir;
        root.size = stat.size;
        root.mtime_ns = stat.mtime_ns;
        root.attributes = stat.attributes;
        if (const Result<void> added = add_node(tree, std::move(root)); !added.ok()) {
            return added;
        }

        if (!stat.is_dir) {
            continue;
        }

        const fs::WalkResult walk = fs::walk_directory(utf8, true);
        if (!walk.errors.empty()) {
            return io_status(walk.errors.front().status, "walk '" + walk.errors.front().path + "'");
        }
        for (const fs::DirEntry& entry : walk.entries) {
            if (entry.is_symlink) {
                return {CoreError::kUnsupportedEntry, "symbolic links are not supported in v1: '" + entry.path + "'"};
            }
            // walk returns paths prefixed with the item path: strip it and
            // re-attach the item's own name.
            if (entry.path.compare(0, utf8.size(), utf8) != 0) {
                return {CoreError::kInvalidArgument,
                        "walk returned an unexpected path '" + entry.path + "'"};
            }
            std::string rel = basename;
            if (entry.path.size() > utf8.size()) {
                rel += entry.path.substr(utf8.size());
            }
            SourceNode child;
            child.rel = std::move(rel);
            child.fs_path = entry.path;
            child.is_dir = entry.is_dir;
            child.size = entry.size;
            child.mtime_ns = entry.mtime_ns;
            child.attributes = entry.attributes;
            if (const Result<void> added = add_node(tree, std::move(child)); !added.ok()) {
                return added;
            }
        }
    }

    // Link every node to its parent directory.
    for (std::uint64_t index = 0; index < tree.nodes.size(); ++index) {
        const std::string parent = parent_of(tree.nodes[index].rel);
        if (parent.empty()) {
            continue;
        }
        const auto found = tree.by_path.find(parent);
        if (found == tree.by_path.end()) {
            return {CoreError::kInvalidArgument, "missing parent directory for '" + tree.nodes[index].rel + "'"};
        }
        tree.nodes[index].parent = found->second;
        tree.nodes[found->second].children.push_back(index);
    }

    // Deterministic order: directories first, then by name (byte order).
    for (SourceNode& node : tree.nodes) {
        std::sort(node.children.begin(), node.children.end(), [&tree](std::uint64_t left, std::uint64_t right) {
            const SourceNode& a = tree.nodes[left];
            const SourceNode& b = tree.nodes[right];
            if (a.is_dir != b.is_dir) {
                return a.is_dir;
            }
            return name_of(a.rel) < name_of(b.rel);
        });
    }
    return {};
}

// Pre-order emission into the TOC. Records the node order for the packing pass.
void emit_entry(std::uint64_t node_index, SourceTree& tree, format::Toc& toc,
                std::vector<std::uint64_t>& order) {
    SourceNode& node = tree.nodes[node_index];
    order.push_back(node_index);

    format::TocEntry entry;
    entry.type = node.is_dir ? format::EntryType::kDir : format::EntryType::kFile;
    const std::string name = name_of(node.rel);
    entry.name.assign(reinterpret_cast<const std::byte*>(name.data()),
                      reinterpret_cast<const std::byte*>(name.data()) + name.size());
    entry.name_encoding = 0;  // UTF-8
    if (node.parent != kNoParent) {
        entry.parent = tree.nodes[node.parent].toc_index;
    }
    entry.mtime = node.mtime_ns;
    constexpr std::uint32_t kReadOnlyAttribute = 0x1;  // DOS FILE_ATTRIBUTE_READONLY
    entry.mode = node.is_dir ? 0755u : ((node.attributes & kReadOnlyAttribute) != 0 ? 0444u : 0644u);
    entry.dos_attr = node.attributes;
    if (!node.is_dir) {
        entry.size = 0;
        entry.extents = std::vector<format::Extent>{};
    }

    node.toc_index = toc.entries.size();
    toc.entries.push_back(std::move(entry));

    for (const std::uint64_t child : node.children) {
        emit_entry(child, tree, toc, order);
    }
}

// ---------------------------------------------------------------------------
// Sequential output helpers
// ---------------------------------------------------------------------------

bool write_bytes(std::ofstream& out, std::span<const std::byte> data) {
    if (data.empty()) {
        return true;
    }
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(out);
}

bool write_zeros(std::ofstream& out, std::uint64_t count) {
    static constexpr std::array<std::byte, 4096> kZeros{};
    while (count > 0) {
        const std::size_t chunk =
            static_cast<std::size_t>(std::min<std::uint64_t>(count, kZeros.size()));
        if (!write_bytes(out, std::span<const std::byte>(kZeros).first(chunk))) {
            return false;
        }
        count -= chunk;
    }
    return true;
}

void add_extent(std::vector<format::Extent>& extents, std::uint64_t block, std::uint64_t offset,
                std::uint64_t length) {
    if (!extents.empty()) {
        format::Extent& last = extents.back();
        if (last.block == block && last.offset_in_block + last.length == offset) {
            last.length += length;  // contiguous run: merge
            return;
        }
    }
    extents.push_back(format::Extent{block, offset, length});
}

// ---------------------------------------------------------------------------
// Solid block assembly
// ---------------------------------------------------------------------------

// One block handed from the packing thread to the compression pool.
struct PendingBlock {
    std::uint64_t index = 0;
    std::vector<std::byte> raw;
    std::vector<std::byte> context;
    std::vector<std::byte> alternate_context;
};

// One block after the compression stage: the payload to write (compressed or
// raw) plus everything the BLKX record needs.
struct FinishedBlock {
    std::uint64_t index = 0;
    Status status;
    std::uint16_t codec_id = format::kCodecStore;
    std::uint16_t flags = format::kBlkfChecksum;
    std::vector<std::byte> payload;
    std::uint32_t uncompressed_size = 0;
    std::uint32_t checksum = 0;
    std::size_t raw_bytes = 0;  // backpressure accounting
    bool uses_media_schema2 = false;
};

// Cheap incompressibility probe: sample a few positions and count 4-byte LZ
// matches plus byte-distribution uniformity. Blocks with almost no matches and
// near-uniform bytes (already-compressed/encrypted/media payloads like
// JPG/MP4/CR3/AVI) are stored directly, saving full LZ+entropy work. Text and
// structured data (many matches or skewed distribution) are never skipped.
bool looks_incompressible(std::span<const std::byte> data) {
    if (data.size() < 4096) {
        return false;
    }
    static constexpr std::size_t kSampleBytes = 4096;
    static constexpr std::size_t kSamples = 4;
    static constexpr std::uint32_t kHashSize = 1u << 12;  // 4096 entries

    const std::size_t step = data.size() / kSamples;
    std::size_t total = 0;
    std::size_t matched = 0;
    std::array<std::uint32_t, 256> counts{};
    std::array<std::int32_t, kHashSize> table{};

    for (std::size_t s = 0; s < kSamples; ++s) {
        const std::size_t start = std::min(s * step, data.size());
        const std::size_t count = std::min(kSampleBytes, data.size() - start);
        if (count < 8) {
            continue;
        }
        for (std::size_t i = 0; i < count; ++i) {
            ++counts[std::to_integer<unsigned char>(data[start + i])];
        }
        table.fill(-1);
        std::size_t i = 0;
        const std::size_t limit = count - 4;
        while (i < limit) {
            const std::uint32_t v =
                static_cast<std::uint32_t>(std::to_integer<unsigned char>(data[start + i])) |
                (static_cast<std::uint32_t>(std::to_integer<unsigned char>(data[start + i + 1])) << 8) |
                (static_cast<std::uint32_t>(std::to_integer<unsigned char>(data[start + i + 2])) << 16) |
                (static_cast<std::uint32_t>(std::to_integer<unsigned char>(data[start + i + 3])) << 24);
            const std::uint32_t h = (v * 2654435761u) >> 20;  // top 12 bits
            const std::int32_t prev = table[h];
            table[h] = static_cast<std::int32_t>(i);
            if (prev >= 0) {
                const std::size_t p = static_cast<std::size_t>(prev);
                std::size_t mlen = 0;
                const std::size_t maxl = std::min<std::size_t>(count - i, 64);
                while (mlen < maxl && data[start + p + mlen] == data[start + i + mlen]) {
                    ++mlen;
                }
                if (mlen >= 4) {
                    matched += mlen;
                    total += mlen;
                    i += mlen;
                    continue;
                }
            }
            ++total;
            ++i;
        }
        total += (count - std::min(i, count));
    }

    if (total == 0) {
        return false;
    }
    // Fewer than 2% matched bytes means LZ cannot pay off its overhead.
    if (matched * 50u >= total) {
        return false;
    }
    // Also require near-uniform byte distribution (high entropy). This keeps
    // slightly skewed payloads (where rANS can still win) on the normal path.
    std::uint64_t sum_sq = 0;
    std::size_t hist_total = 0;
    for (const std::uint32_t c : counts) {
        sum_sq += static_cast<std::uint64_t>(c) * c;
        hist_total += c;
    }
    if (hist_total == 0) {
        return false;
    }
    // ratio = sum_sq * 256 / hist_total^2; skip only when ratio <= 1.08.
    return sum_sq * 256u <= static_cast<std::uint64_t>(hist_total) *
                               static_cast<std::uint64_t>(hist_total) * 108u / 100u;
}

// Solid block assembly with a parallel compression pipeline:
//
//   packing thread (append) -> bounded job queue -> compression pool
//                                                    |
//                                       ordered results map
//                                                    |
//                                            writer thread -> file
//
// Block boundaries and extents are decided by the packing thread alone, so
// they do not depend on the number of workers. The writer thread only ever
// commits the result with the lowest uncommitted index, so BLKX records,
// offsets and header counters are identical for any thread count. The job
// queue is bounded by bytes (threads * block_size), which applies
// backpressure to the packing thread.
class SolidWriter {
public:
    SolidWriter(std::ofstream& out, std::uint64_t& offset, const AddOptions& options,
                std::uint64_t files_total, std::uint64_t bytes_total)
        : out_(out),
          offset_(offset),
          options_(options),
          files_total_(files_total),
          bytes_total_(bytes_total) {
        buffer_.reserve(options.block_size);
        const std::size_t workers =
            static_cast<std::size_t>(options.threads > 1 ? options.threads : 1);
        byte_limit_ = workers * static_cast<std::size_t>(options.block_size);
        try {
            writer_ = std::thread([this] { writer_loop(); });
            workers_.reserve(workers);
            for (std::size_t index = 0; index < workers; ++index) {
                workers_.emplace_back([this] { worker_loop(); });
            }
        } catch (const std::system_error&) {
            {
                std::lock_guard lock(mutex_);
                abandon_ = true;
            }
            job_cv_.notify_all();
            result_cv_.notify_all();
            space_cv_.notify_all();
            join();
            startup_status_ = {CoreError::kIoError, "cannot start the packing threads"};
        }
    }

    ~SolidWriter() {
        {
            std::lock_guard lock(mutex_);
            abandon_ = true;
        }
        job_cv_.notify_all();
        result_cv_.notify_all();
        space_cv_.notify_all();
        join();
    }

    SolidWriter(const SolidWriter&) = delete;
    SolidWriter& operator=(const SolidWriter&) = delete;

    Result<void> append(std::span<const std::byte> data, std::vector<format::Extent>& extents) {
        std::size_t position = 0;
        while (position < data.size()) {
            if (detail::is_cancelled(options_.cancel)) {
                return cancelled();
            }
            if (buffer_.size() == options_.block_size) {
                if (const Result<void> flushed = flush(); !flushed.ok()) {
                    return flushed;
                }
            }
            const std::size_t available = options_.block_size - buffer_.size();
            const std::size_t take = std::min(available, data.size() - position);
            // The block index is decided here, by the packing thread, and does
            // not depend on how far the compression pool has progressed.
            const std::uint64_t block = blocks_started_;
            const std::uint64_t in_block = buffer_.size();
            buffer_.insert(buffer_.end(), data.begin() + static_cast<std::ptrdiff_t>(position),
                           data.begin() + static_cast<std::ptrdiff_t>(position + take));
            add_extent(extents, block, in_block, take);
            packed_bytes_.fetch_add(take, std::memory_order_relaxed);
            position += take;
        }
        return {};
    }

    // Adds one planned file range as its own block. Planned blocks never share
    // a block with neighboring file data, and the per-block context travels
    // with the job through the parallel compression pipeline.
    Result<void> append_planned_block(std::span<const std::byte> data,
                                      std::span<const std::byte> context,
                                      std::span<const std::byte> alternate_context,
                                      std::vector<format::Extent>& extents) {
        if (data.empty() || data.size() > options_.block_size) {
            return {CoreError::kInvalidArgument, "planned block is outside the configured size"};
        }
        if (const Result<void> flushed = flush(); !flushed.ok()) {
            return flushed;
        }
        if (detail::is_cancelled(options_.cancel)) {
            return cancelled();
        }
        PendingBlock job;
        job.index = blocks_started_;
        job.raw.assign(data.begin(), data.end());
        job.context.assign(context.begin(), context.end());
        job.alternate_context.assign(alternate_context.begin(), alternate_context.end());
        const std::uint64_t block_index = job.index;
        if (const Result<void> submitted = submit_job(std::move(job)); !submitted.ok()) {
            return submitted;
        }
        add_extent(extents, block_index, 0, data.size());
        packed_bytes_.fetch_add(data.size(), std::memory_order_relaxed);
        return {};
    }

    // Called once per packed file, before the next file starts.
    void note_file_done() { files_done_.fetch_add(1, std::memory_order_relaxed); }

    Result<void> finish() {
        if (const Result<void> flushed = flush(); !flushed.ok()) {
            return flushed;
        }
        {
            std::lock_guard lock(mutex_);
            submitted_all_ = true;
        }
        result_cv_.notify_all();
        join();
        return writer_status_;
    }

    [[nodiscard]] const std::vector<format::BlockIndexEntry>& block_entries() const noexcept {
        return block_entries_;
    }

    [[nodiscard]] std::uint64_t packed_bytes() const noexcept {
        return packed_bytes_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] bool uses_media_schema2() const noexcept {
        return media_schema2_committed_;
    }

private:
    static Result<void> cancelled() {
        return {CoreError::kInterrupted, "archive creation cancelled"};
    }

    // Hands the full buffer to the pool. Blocks while the in-flight byte
    // budget is exhausted (backpressure).
    Result<void> flush() {
        if (!startup_status_.ok()) {
            return startup_status_;
        }
        if (buffer_.empty()) {
            return {};
        }
        if (detail::is_cancelled(options_.cancel)) {
            return cancelled();
        }

        PendingBlock job;
        job.index = blocks_started_;
        job.raw.swap(buffer_);
        buffer_.reserve(options_.block_size);

        return submit_job(std::move(job));
    }

    Result<void> submit_job(PendingBlock job) {
        {
            std::unique_lock lock(mutex_);
            space_cv_.wait(lock, [this] {
                return abandon_ || stop_ || bytes_in_flight_ < byte_limit_ ||
                       detail::is_cancelled(options_.cancel);
            });
            if (abandon_) {
                return cancelled();
            }
            if (stop_) {
                return stop_status_;
            }
            if (detail::is_cancelled(options_.cancel)) {
                return cancelled();
            }
            bytes_in_flight_ += job.raw.size();
            jobs_.push_back(std::move(job));
            ++submitted_;
            ++blocks_started_;
        }
        job_cv_.notify_one();
        return {};
    }

    FinishedBlock compress_block(PendingBlock job) {
        FinishedBlock done;
        done.index = job.index;
        done.raw_bytes = job.raw.size();
        done.uncompressed_size = static_cast<std::uint32_t>(job.raw.size());
        done.checksum = util::crc32c(job.raw);

        // Empty keeps the default (DGLZ2). STORE never invokes a compressor,
        // whatever the compression policy says.
        const std::uint16_t requested_codec = options_.codec.value_or(format::kCodecDglz2);
        if (options_.compression == Compression::kStore ||
            requested_codec == format::kCodecStore) {
            done.payload = std::move(job.raw);
            return done;
        }
        const CodecEntry* codec = find_codec(requested_codec);
        if (codec == nullptr || codec->compress == nullptr) {
            done.status = {CoreError::kUnsupportedEntry,
                           "compression codec " + std::to_string(requested_codec) +
                               " is not available in this build"};
            return done;
        }
        // Fast path for already-compressed/encrypted payloads (jpg/mp4/cr3/avi/...):
        // skip expensive LZ parsing when sampled data is clearly incompressible.
        const bool lz_family = codec->id == format::kCodecDglz || codec->id == format::kCodecDglz2;
        if (lz_family && looks_incompressible(job.raw)) {
            done.payload = std::move(job.raw);
            return done;
        }
        std::vector<std::byte> compressed;
        const bool max_preset = options_.compression == Compression::kMax;
        const Status status = codec->compress_with_context != nullptr
                                  ? codec->compress_with_context(
                                        job.raw, max_preset, job.context,
                                        job.alternate_context, compressed)
                                  : codec->compress(job.raw, max_preset, compressed);
        if (!status.ok()) {
            done.status = status;
            return done;
        }
        // kAuto / kFast / kMax all keep the compressed payload only when it is
        // strictly smaller; otherwise the block is stored.
        if (compressed.size() < job.raw.size()) {
            done.codec_id = codec->id;
            done.flags |= format::kBlkfCompressed;
            done.uses_media_schema2 =
                codec->id == codec::media::kCodecMedia &&
                codec::media::detail::payload_uses_png_schema2(compressed);
            done.payload = std::move(compressed);
        } else {
            done.payload = std::move(job.raw);
        }
        return done;
    }

    void worker_loop() {
        for (;;) {
            PendingBlock job;
            {
                std::unique_lock lock(mutex_);
                job_cv_.wait(lock, [this] { return abandon_ || stop_ || !jobs_.empty(); });
                if (abandon_ || stop_) {
                    return;
                }
                job = std::move(jobs_.front());
                jobs_.pop_front();
            }

            const std::uint64_t index = job.index;
            FinishedBlock done;
            try {
                done = compress_block(std::move(job));
            } catch (const std::bad_alloc&) {
                done = FinishedBlock{};
                done.index = index;
                done.status = {CoreError::kOutOfMemory};
            } catch (...) {
                done = FinishedBlock{};
                done.index = index;
                done.status = {CoreError::kCodecError, "compression failed"};
            }

            {
                std::lock_guard lock(mutex_);
                try {
                    finished_.emplace(done.index, std::move(done));
                } catch (const std::bad_alloc&) {
                    stop_ = true;
                    stop_status_ = {CoreError::kOutOfMemory};
                }
            }
            result_cv_.notify_all();
        }
    }

    void writer_loop() {
        for (;;) {
            FinishedBlock block;
            {
                std::unique_lock lock(mutex_);
                result_cv_.wait(lock, [this] {
                    return abandon_ || finished_.count(committed_) != 0 || stop_ ||
                           (submitted_all_ && committed_ == submitted_);
                });
                if (abandon_) {
                    return;
                }
                const auto next = finished_.find(committed_);
                if (next == finished_.end()) {
                    // No result for the next index: either everything is done
                    // or the pipeline stopped before it could be produced.
                    writer_status_ = stop_ ? stop_status_ : Status{};
                    return;
                }
                block = std::move(next->second);
                finished_.erase(next);
            }

            if (!block.status.ok()) {
                // The lowest uncommitted index failed: that is the first error.
                std::lock_guard lock(mutex_);
                stop_ = true;
                stop_status_ = block.status;
                writer_status_ = block.status;
                space_cv_.notify_all();
                job_cv_.notify_all();
                return;
            }

            Result<void> written;
            try {
                written = commit_block(block);
            } catch (const std::bad_alloc&) {
                written = {CoreError::kOutOfMemory};
            }
            if (!written.ok()) {
                std::lock_guard lock(mutex_);
                stop_ = true;
                stop_status_ = written.status();
                writer_status_ = written.status();
                space_cv_.notify_all();
                job_cv_.notify_all();
                return;
            }

            {
                std::lock_guard lock(mutex_);
                ++committed_;
                bytes_in_flight_ -= block.raw_bytes;
                space_cv_.notify_all();
                if (submitted_all_ && committed_ == submitted_) {
                    writer_status_ = Status{};
                    return;
                }
            }
        }
    }

    // Writes one ordered block: padding, BLK header, payload, BLKX record and
    // the progress event. Runs on the writer thread only.
    Result<void> commit_block(const FinishedBlock& block) {
        const std::uint64_t start = align_up(offset_, options_.block_alignment);
        if (!write_zeros(out_, start - offset_)) {
            return {CoreError::kIoError, "write block padding"};
        }

        format::BlockHeader header;
        header.block_index = static_cast<std::uint32_t>(block.index);
        header.compressed_size = static_cast<std::uint32_t>(block.payload.size());
        header.uncompressed_size = block.uncompressed_size;
        header.codec_id = block.codec_id;
        header.flags = block.flags;
        header.payload_checksum = block.checksum;

        std::array<std::byte, format::kBlockHeaderSize> header_bytes{};
        if (format::encode_block_header(header, header_bytes) != format::FormatError::kOk) {
            return {CoreError::kFormatError, "cannot encode a block header"};
        }
        if (!write_bytes(out_, header_bytes) || !write_bytes(out_, block.payload)) {
            return {CoreError::kIoError, "write block"};
        }

        format::BlockIndexEntry entry;
        entry.offset = start;
        entry.compressed_size = header.compressed_size;
        entry.uncompressed_size = block.uncompressed_size;
        entry.codec_id = block.codec_id;
        entry.flags = block.flags;
        entry.checksum_alg = 1;  // CRC32C of the uncompressed payload
        entry.checksum = block.checksum;
        block_entries_.push_back(entry);
        media_schema2_committed_ =
            media_schema2_committed_ || block.uses_media_schema2;

        offset_ = start + format::kBlockHeaderSize + block.payload.size();

        ProgressEvent event;
        event.phase = ProgressPhase::kPack;
        event.entries_done = files_done_.load(std::memory_order_relaxed);
        event.entries_total = files_total_;
        event.bytes_done = packed_bytes_.load(std::memory_order_relaxed);
        event.bytes_total = bytes_total_;
        event.block_index = block.index;
        detail::report_progress(options_.progress, event);
        return {};
    }

    void join() {
        if (writer_.joinable()) {
            writer_.join();
        }
        {
            // Release idle workers: after the writer is done no job can arrive.
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        job_cv_.notify_all();
        for (std::thread& worker : workers_) {
            if (worker.joinable()) {
                worker.join();
            }
        }
        workers_.clear();
    }

    std::ofstream& out_;
    std::uint64_t& offset_;
    const AddOptions& options_;
    std::uint64_t files_total_ = 0;
    std::uint64_t bytes_total_ = 0;

    // Packing thread only.
    std::vector<std::byte> buffer_;
    std::uint64_t blocks_started_ = 0;

    // Shared monotonic counters for progress (read by the writer thread).
    std::atomic<std::uint64_t> files_done_{0};
    std::atomic<std::uint64_t> packed_bytes_{0};

    // Writer thread only.
    std::vector<format::BlockIndexEntry> block_entries_;
    bool media_schema2_committed_ = false;

    // Pipeline state, guarded by mutex_.
    std::mutex mutex_;
    std::condition_variable job_cv_;
    std::condition_variable result_cv_;
    std::condition_variable space_cv_;
    std::deque<PendingBlock> jobs_;
    std::map<std::uint64_t, FinishedBlock> finished_;
    std::uint64_t submitted_ = 0;
    std::uint64_t committed_ = 0;
    std::size_t bytes_in_flight_ = 0;
    std::size_t byte_limit_ = 0;
    bool submitted_all_ = false;
    bool stop_ = false;
    bool abandon_ = false;
    Status stop_status_;
    Status writer_status_;
    Status startup_status_;

    std::vector<std::thread> workers_;
    std::thread writer_;
};

// ---------------------------------------------------------------------------
// Metadata helpers
// ---------------------------------------------------------------------------

std::vector<std::byte> text_bytes(std::string_view text) {
    std::vector<std::byte> out;
    out.reserve(text.size());
    for (const char character : text) {
        out.push_back(static_cast<std::byte>(static_cast<unsigned char>(character)));
    }
    return out;
}

std::int64_t now_ns() {
    using namespace std::chrono;
    const auto since_epoch = system_clock::now().time_since_epoch();
    return duration_cast<nanoseconds>(since_epoch).count();
}

bool has_png_signature(std::string_view path) {
    constexpr std::array<std::byte, 8> kPngSignature{
        std::byte{0x89}, std::byte{'P'}, std::byte{'N'}, std::byte{'G'},
        std::byte{0x0D}, std::byte{0x0A}, std::byte{0x1A}, std::byte{0x0A}};
    fs::IoStatus io;
    fs::FileHandle handle = fs::FileHandle::open_for_read(path, io);
    if (!io.ok()) {
        return false;
    }
    std::array<std::byte, kPngSignature.size()> signature{};
    const std::size_t received = handle.read(signature, io);
    return io.ok() && received == signature.size() && signature == kPngSignature;
}

}  // namespace

Result<void> create_archive(const std::filesystem::path& archive,
                            std::span<const std::filesystem::path> items,
                            const AddOptions& options) try {
    // Resolve the resource limits for the whole operation (RAII: restored on
    // every exit path). The writer itself is CPU-only, so it resolves a CPU
    // snapshot: an explicit GPU selection must not reserve VRAM for work that
    // can never use it.
    const std::unique_ptr<ResourceBackend> resource_backend = make_resource_backend();
    ResourceLimits writer_limits = options.resources;
    writer_limits.device = -1;
    writer_limits.device_uuid.reset();
    const Result<ResourceScope, ResourceError> resource_scope =
        ResourceScope::begin(writer_limits, *resource_backend);
    if (!resource_scope.ok()) {
        return detail::resource_status(resource_scope.error());
    }

    if (options.block_size < format::kMinDefaultBlockSize ||
        options.block_size > format::kMaxDefaultBlockSize || options.block_size % 4096 != 0) {
        return {CoreError::kInvalidArgument,
                "block_size must be a multiple of 4096 in [256 KiB, 256 MiB]"};
    }
    if (!format::is_valid_block_alignment(options.block_alignment)) {
        return {CoreError::kInvalidArgument, "block_alignment must be 512, 4096 or 65536"};
    }
    if (options.threads < 1) {
        return {CoreError::kInvalidArgument, "threads must be >= 1"};
    }
    if (options.codec.has_value()) {
        const CodecEntry* codec = find_codec(*options.codec);
        if (codec == nullptr ||
            (*options.codec != format::kCodecStore && codec->compress == nullptr)) {
            return {CoreError::kUnsupportedEntry,
                    "compression codec " + std::to_string(*options.codec) +
                        " is not available for writing in this build"};
        }
    }

    SourceTree tree;
    if (const Result<void> collected = collect_tree(items, tree); !collected.ok()) {
        return collected;
    }

    format::Toc toc;
    std::vector<std::uint64_t> order;
    for (std::uint64_t index = 0; index < tree.nodes.size(); ++index) {
        if (tree.nodes[index].parent != kNoParent) {
            continue;
        }
        emit_entry(index, tree, toc, order);
    }
    if (!toc.entries.empty()) {
        toc.toc_flags = format::kTocfTimes | format::kTocfNamesUtf8;
    }

    const std::string archive_utf8 = detail::path_to_utf8(archive);
    const std::string temp_utf8 = archive_utf8 + ".dgm-tmp-" + detail::unique_suffix();
    const std::filesystem::path temp_path = detail::path_from_utf8(temp_utf8);
    detail::TempFileGuard temp_guard(temp_path);

    std::ofstream out(temp_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return {CoreError::kIoError, "cannot create '" + temp_utf8 + "'"};
    }

    std::uint64_t offset = 0;
    if (!write_zeros(out, format::kFileHeaderSize)) {
        return {CoreError::kIoError, "write header placeholder"};
    }
    offset = format::kFileHeaderSize;

    // META chunk right after the header.
    format::MetaInfo meta;
    meta.creator_name = text_bytes("Digamma");
    meta.creator_version = text_bytes(kVersion);
    meta.created_ns = options.created_ns.value_or(now_ns());
#ifdef _WIN32
    meta.os = std::uint8_t{1};
#else
    meta.os = std::uint8_t{2};
#endif
    // Informational: STORE when blocks are never compressed, otherwise the
    // preset the compression policy asks for.
    const bool store_blocks =
        options.compression == Compression::kStore ||
        options.codec.value_or(format::kCodecDglz2) == format::kCodecStore;
    meta.compression_mode = text_bytes(store_blocks ? "store"
                                                    : options.compression == Compression::kMax
                                                          ? "max"
                                                          : "fast");
    const std::vector<std::byte> meta_chunk =
        format::build_store_chunk(format::kChunkMeta, 1, format::encode_meta(meta));
    if (!write_bytes(out, meta_chunk)) {
        return {CoreError::kIoError, "write META chunk"};
    }
    offset += meta_chunk.size();

    // Blocks: file contents in TOC order.
    std::uint64_t files_total = 0;
    std::uint64_t bytes_total = 0;
    for (const SourceNode& node : tree.nodes) {
        if (!node.is_dir) {
            ++files_total;
            bytes_total += node.size;
        }
    }
    SolidWriter solid(out, offset, options, files_total, bytes_total);
    const bool media_planning =
        options.codec.has_value() && *options.codec == codec::media::kCodecMedia &&
        options.compression != Compression::kStore;
    for (const std::uint64_t node_index : order) {
        SourceNode& node = tree.nodes[node_index];
        if (node.is_dir) {
            continue;
        }
        if (detail::is_cancelled(options.cancel)) {
            return {CoreError::kInterrupted, "archive creation cancelled"};
        }
        format::TocEntry& entry = toc.entries[static_cast<std::size_t>(node.toc_index)];
        std::vector<format::Extent>& extents = *entry.extents;

        if (media_planning && has_png_signature(node.fs_path)) {
            Result<detail::SourceSnapshot> snapshot =
                detail::snapshot_source_file(detail::path_from_utf8(node.fs_path), options.cancel);
            if (snapshot) {
                detail::SourceSnapshot stable = std::move(snapshot).value();
                Result<detail::PngSourcePlan> planned =
                    detail::plan_png_source_file(stable, options.block_size, options.cancel);
                if (!planned) {
                    return planned.status();
                }
                entry.size = stable.size();

                if (planned.value().media_png_transform) {
                    std::ifstream input(stable.path(), std::ios::binary);
                    if (!input) {
                        return {CoreError::kIoError, "cannot read the stable PNG snapshot"};
                    }
                    for (const detail::PlannedBlock& block :
                         planned.value().file_blocks.blocks) {
                        if (block.ranges.size() != 1 || block.ranges[0].file_index != 0 ||
                            block.ranges[0].length > options.block_size ||
                            block.ranges[0].length > std::numeric_limits<std::size_t>::max()) {
                            return {CoreError::kFormatError, "invalid planned PNG block"};
                        }
                        const detail::SourceRange& range = block.ranges[0];
                        if (detail::is_cancelled(options.cancel)) {
                            return {CoreError::kInterrupted, "archive creation cancelled"};
                        }
                        const Result<void> packed = detail::read_and_commit_planned_range(
                            input, range, options.cancel,
                            [&](std::span<const std::byte> raw) {
                                return solid.append_planned_block(
                                    raw, block.context, block.alternate_context, extents);
                            });
                        if (!packed.ok()) {
                            return packed;
                        }
                    }
                    solid.note_file_done();
                    continue;
                }

                // Unsupported/malformed PNGs use ordinary MEDIA recipe 0,
                // but still pack from the one stable snapshot.
                std::ifstream input(stable.path(), std::ios::binary);
                if (!input) {
                    return {CoreError::kIoError, "cannot read the stable source snapshot"};
                }
                std::array<std::byte, 64 * 1024> buffer{};
                std::uint64_t total = 0;
                for (;;) {
                    if (detail::is_cancelled(options.cancel)) {
                        return {CoreError::kInterrupted, "archive creation cancelled"};
                    }
                    input.read(reinterpret_cast<char*>(buffer.data()),
                               static_cast<std::streamsize>(buffer.size()));
                    const std::streamsize got = input.gcount();
                    if (got < 0 || (got == 0 && !input.eof())) {
                        return {CoreError::kIoError, "read the stable source snapshot"};
                    }
                    if (got == 0) {
                        break;
                    }
                    const std::size_t received = static_cast<std::size_t>(got);
                    if (const Result<void> packed =
                            solid.append(std::span(buffer).first(received), extents);
                        !packed.ok()) {
                        return packed;
                    }
                    total += received;
                }
                entry.size = total;
                solid.note_file_done();
                continue;
            }
            if (snapshot.error() != CoreError::kTooLarge) {
                return snapshot.status();
            }
            // Over-cap candidates retain the existing bounded streaming path.
        }

        fs::IoStatus io;
        fs::FileHandle handle = fs::FileHandle::open_for_read(node.fs_path, io);
        if (!io.ok()) {
            return io_status(io, "open '" + node.fs_path + "'");
        }

        std::array<std::byte, 64 * 1024> buffer{};
        std::uint64_t total = 0;
        for (;;) {
            if (detail::is_cancelled(options.cancel)) {
                return {CoreError::kInterrupted, "archive creation cancelled"};
            }
            const std::size_t received = handle.read(buffer, io);
            if (!io.ok()) {
                return io_status(io, "read '" + node.fs_path + "'");
            }
            if (received == 0) {
                break;
            }
            if (const Result<void> packed = solid.append(std::span(buffer).first(received), extents);
                !packed.ok()) {
                return packed;
            }
            total += received;
        }
        entry.size = total;
        solid.note_file_done();
    }
    if (const Result<void> finished = solid.finish(); !finished.ok()) {
        return finished;
    }

    // Self-describing codec table: one entry per codec that was actually used
    // (STORE is implicit), with its default parameters from the registry.
    // Readers may ignore it; `dgm i` displays it.
    std::vector<std::uint16_t> used_codecs;
    for (const format::BlockIndexEntry& block : solid.block_entries()) {
        if (block.codec_id == format::kCodecStore ||
            std::find(used_codecs.begin(), used_codecs.end(), block.codec_id) != used_codecs.end()) {
            continue;
        }
        used_codecs.push_back(block.codec_id);
    }
    for (const std::uint16_t used : used_codecs) {
        const CodecEntry* codec = find_codec(used);
        if (codec == nullptr || codec->encode_params == nullptr) {
            return {CoreError::kUnsupportedEntry,
                    "cannot describe the parameters of codec " + std::to_string(used)};
        }
        format::CodecInfo entry;
        entry.codec_id = used;
        entry.name = text_bytes(codec->name);
        std::vector<std::byte> params;
        if (const Status encoded =
                codec->encode_params(options.compression == Compression::kMax, params);
            !encoded.ok()) {
            return encoded;
        }
        entry.params = std::move(params);
        toc.codecs.push_back(std::move(entry));
    }

    {
        ProgressEvent event;
        event.phase = ProgressPhase::kPack;
        event.entries_done = files_total;
        event.entries_total = files_total;
        event.bytes_done = solid.packed_bytes();
        event.bytes_total = bytes_total;
        event.block_index = solid.block_entries().size();
        detail::report_progress(options.progress, event);
    }

    const bool has_blocks = !solid.block_entries().empty();
    const std::uint64_t toc_offset =
        has_blocks ? align_up(offset, 8) : align_up(offset, options.block_alignment);
    if (!write_zeros(out, toc_offset - offset)) {
        return {CoreError::kIoError, "write padding before the TOC"};
    }
    offset = toc_offset;

    const format::Result<std::vector<std::byte>> toc_payload = format::encode_toc(toc);
    if (!toc_payload.ok()) {
        return format_status(toc_payload.error(), "encode TOC");
    }
    const std::vector<std::byte> toc_chunk =
        format::build_store_chunk(format::kChunkToc, 1, toc_payload.value());
    if (!write_bytes(out, toc_chunk)) {
        return {CoreError::kIoError, "write TOC chunk"};
    }
    offset += toc_chunk.size();

    std::uint64_t blkx_offset = format::kNoOffset;
    std::uint32_t blkx_size = 0;
    if (has_blocks) {
        blkx_offset = offset;
        const std::vector<std::byte> blkx_payload =
            format::encode_block_index(solid.block_entries());
        const std::vector<std::byte> blkx_chunk =
            format::build_store_chunk(format::kChunkBlkx, 1, blkx_payload);
        if (!write_bytes(out, blkx_chunk)) {
            return {CoreError::kIoError, "write BLKX chunk"};
        }
        blkx_size = static_cast<std::uint32_t>(blkx_payload.size());
        offset += blkx_chunk.size();
    }

    // Footer: the authoritative description of the layout.
    format::Footer footer;
    footer.archive_size = offset + format::kFooterSize;
    footer.toc_offset = toc_offset;
    footer.blkx_offset = blkx_offset;
    footer.pathx_offset = format::kNoOffset;
    footer.toc_size = static_cast<std::uint32_t>(toc_payload.value().size());
    footer.blkx_size = blkx_size;
    footer.pathx_size = 0;
    footer.flags = 0;

    std::array<std::byte, format::kFooterSize> footer_bytes{};
    if (format::encode_footer(footer, footer_bytes) != format::FormatError::kOk) {
        return {CoreError::kFormatError, "cannot encode the footer"};
    }
    if (!write_bytes(out, footer_bytes)) {
        return {CoreError::kIoError, "write footer"};
    }
    offset += format::kFooterSize;

    // Header: written last because it carries counts and offsets.
    std::uint64_t total_original = 0;
    std::uint64_t total_payload = 0;
    for (const format::TocEntry& entry : toc.entries) {
        if (entry.type == format::EntryType::kFile && entry.size) {
            total_original += *entry.size;
        }
    }
    for (const format::BlockIndexEntry& block : solid.block_entries()) {
        total_payload += block.compressed_size;
    }

    format::FileHeader header;
    header.flags_required = 0;
    header.flags_optional = format::kHdrfMeta | format::kHdrfNamesUtf8 | format::kHdrfSolid |
                            (has_blocks ? format::kHdrfBlkx : 0);
    header.toc_offset = toc_offset;
    header.blkx_offset = blkx_offset;
    header.pathx_offset = format::kNoOffset;
    header.total_size_original = total_original;
    header.total_size_payload = total_payload;
    header.block_count = solid.block_entries().size();
    header.entry_count = toc.entries.size();
    header.block_alignment = options.block_alignment;
    header.default_block_size = options.block_size;
    header.creator_version = (static_cast<std::uint32_t>(DIGAMMA_VERSION_MAJOR) << 16) |
                             (static_cast<std::uint32_t>(DIGAMMA_VERSION_MINOR) << 8) |
                             static_cast<std::uint32_t>(DIGAMMA_VERSION_PATCH);
    if (std::find(used_codecs.begin(), used_codecs.end(), codec::media::kCodecMedia) !=
        used_codecs.end()) {
        header.min_reader_version = solid.uses_media_schema2() ? 8 : 7;
    }

    std::array<std::byte, format::kFileHeaderSize> header_bytes{};
    if (format::encode_file_header(header, header_bytes) != format::FormatError::kOk) {
        return {CoreError::kFormatError, "cannot encode the file header"};
    }
    out.seekp(0);
    if (!out) {
        return {CoreError::kIoError, "cannot seek to the header"};
    }
    if (!write_bytes(out, header_bytes)) {
        return {CoreError::kIoError, "write header"};
    }
    out.flush();
    if (!out) {
        return {CoreError::kIoError, "flush archive"};
    }
    out.close();
    if (!out) {
        return {CoreError::kIoError, "close archive"};
    }

    const fs::IoStatus replaced = fs::atomic_replace(temp_utf8, archive_utf8);
    if (!replaced.ok()) {
        return io_status(replaced, "replace '" + archive_utf8 + "'");
    }
    temp_guard.release();
    return {};
} catch (const std::bad_alloc&) {
    // The core API reports failures through Status, never exceptions.
    return {CoreError::kOutOfMemory};
}

}  // namespace digamma::core
