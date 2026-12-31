#pragma once

// Internal parallel block pipeline used by archive extraction: a pool of
// decode workers fills an LRU cache bounded by bytes; the extraction loop
// consumes blocks in order and waits only for the block it needs next.

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "archive_internal.hpp"

namespace digamma::core::detail {

// Supplies decompressed blocks to the extraction loop. get() returns a span
// valid until the next get(); loaded_new() reports whether the block was
// produced for the first time (ordered progress).
//
// Single-consumer contract: get() and loaded_new() are called sequentially
// from one thread (the extraction loop); only one get() may be in flight at a
// time and only the span of the latest get() stays valid.
class BlockSource {
public:
    virtual ~BlockSource() = default;
    virtual Result<std::span<const std::byte>> get(std::uint64_t index) = 0;
    [[nodiscard]] virtual bool loaded_new() const noexcept = 0;
};

// Decodes one block; defaults to load_block() on the archive. Tests inject a
// controllable loader to exercise the cache and the pool deterministically.
using BlockLoader = std::function<Result<std::vector<std::byte>>(std::uint64_t)>;

// Byte-bounded LRU cache of decoded blocks. The block the consumer is waiting
// for (await()) is never evicted: losing it would erase the only wakeup
// condition of ParallelBlockSource::get() and deadlock the extraction loop.
//
// Single-consumer contract: BlockCache itself is not synchronised, and
// await() pins exactly one index at a time. ParallelBlockSource calls it under
// its own mutex from the single extraction thread; callers must not have two
// awaited blocks in flight at once (a second await() replaces the first pin).
class BlockCache {
public:
    explicit BlockCache(std::size_t max_bytes = 0) : max_bytes_(max_bytes) {}

    // Pins `index` until clear_await(): insert() never evicts it.
    void await(std::uint64_t index) noexcept { awaited_ = index; }
    void clear_await() noexcept { awaited_.reset(); }

    [[nodiscard]] bool contains(std::uint64_t index) const {
        return cache_.count(index) != 0;
    }
    [[nodiscard]] std::size_t bytes() const noexcept { return bytes_; }
    [[nodiscard]] std::size_t size() const noexcept { return cache_.size(); }
    [[nodiscard]] std::size_t max_bytes() const noexcept { return max_bytes_; }

    // Returns the cached block and marks it most recently used, or nullptr.
    std::shared_ptr<const std::vector<std::byte>> find(std::uint64_t index) {
        const auto hit = cache_.find(index);
        if (hit == cache_.end()) {
            return nullptr;
        }
        lru_.splice(lru_.begin(), lru_, hit->second.position);
        return hit->second.data;
    }

    // Inserts a decoded block, evicting least-recently-used entries while the
    // byte budget would be exceeded. The awaited block is never a victim.
    // Blocks still held by the caller stay alive through shared_ptr even after
    // eviction.
    void insert(std::uint64_t index, std::vector<std::byte> data) {
        if (const auto existing = cache_.find(index); existing != cache_.end()) {
            bytes_ -= existing->second.data->size();
            lru_.erase(existing->second.position);
            cache_.erase(existing);
        }
        const std::size_t size = data.size();
        while (bytes_ + size > max_bytes_ && !lru_.empty()) {
            auto victim = lru_.end();
            for (auto it = lru_.end(); it != lru_.begin();) {
                --it;
                if (!awaited_ || *it != *awaited_) {
                    victim = it;
                    break;
                }
            }
            if (victim == lru_.end()) {
                // Only the awaited block remains in the cache: it must not be
                // lost, the caller is waiting for it.
                break;
            }
            const std::uint64_t victim_index = *victim;
            lru_.erase(victim);
            const auto it = cache_.find(victim_index);
            if (it != cache_.end()) {
                bytes_ -= it->second.data->size();
                cache_.erase(it);
            }
        }
        std::shared_ptr<const std::vector<std::byte>> shared =
            std::make_shared<const std::vector<std::byte>>(std::move(data));
        lru_.push_front(index);
        bytes_ += size;
        cache_.insert_or_assign(index, Entry{std::move(shared), lru_.begin()});
    }

private:
    struct Entry {
        std::shared_ptr<const std::vector<std::byte>> data;
        std::list<std::uint64_t>::iterator position;
    };

    std::map<std::uint64_t, Entry> cache_;
    std::list<std::uint64_t> lru_;
    std::optional<std::uint64_t> awaited_;
    std::size_t bytes_ = 0;
    std::size_t max_bytes_ = 0;
};

// Parallel path: a pool of decode workers fills an LRU cache bounded by bytes;
// the extraction loop consumes blocks in order and waits only for the block it
// needs next. A failure is stored per block and surfaced when the loop reaches
// that block, so the first reported error is the lowest block index. All
// access to OpenedArchive goes through the pool (load_block serialises the
// underlying format reader I/O).
//
// Single-consumer: get()/loaded_new() must be called sequentially from one
// thread; the block being awaited is pinned in the cache until that get()
// returns. The cache is shared with the worker pool only under mutex_.
class ParallelBlockSource final : public BlockSource {
public:
    ParallelBlockSource(OpenedArchive& archive, int threads, std::atomic_bool* cancel,
                         BlockLoader loader = {})
        : archive_(archive), cancel_(cancel), loader_(std::move(loader)) {
        const std::size_t workers = static_cast<std::size_t>(threads > 1 ? threads : 1);
        slots_ = workers + 1;
        std::size_t largest = 0;
        for (const format::BlockIndexEntry& block : archive.blocks) {
            largest = std::max<std::size_t>(largest, block.uncompressed_size);
        }
        max_bytes_ = std::max<std::size_t>(largest, 1) * slots_;
        cache_ = BlockCache(max_bytes_);
        reported_.assign(archive.blocks.size(), false);
        try {
            workers_.reserve(workers);
            for (std::size_t index = 0; index < workers; ++index) {
                workers_.emplace_back([this] { worker_loop(); });
            }
        } catch (const std::bad_alloc&) {
            fail_startup({CoreError::kOutOfMemory, "cannot start the decode threads"});
        } catch (const std::exception&) {
            fail_startup({CoreError::kIoError, "cannot start the decode threads"});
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
        if (const auto hit = cache_.find(index); hit) {
            last_ = hit;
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
        cache_.await(index);
        request(index);
        prefetch(index);
        cv_.wait(lock, [this, index] {
            return stop_ || is_cancelled(cancel_) || cache_.contains(index) ||
                   errors_.count(index) != 0;
        });
        // The lowest pending error wins over a later cancellation.
        if (const auto failed = errors_.find(index); failed != errors_.end()) {
            cache_.clear_await();
            return failed->second;
        }
        if (is_cancelled(cancel_)) {
            stop_ = true;
            stop_status_ = {CoreError::kInterrupted, "extraction cancelled"};
        }
        if (stop_) {
            cache_.clear_await();
            return stop_status_;
        }
        last_ = cache_.find(index);
        cache_.clear_await();
        if (index < reported_.size() && !reported_[index]) {
            reported_[index] = true;
            loaded_new_ = true;
        }
        return std::span<const std::byte>(*last_);
    }

    [[nodiscard]] bool loaded_new() const noexcept override { return loaded_new_; }

    // Internal observability for tests: requests made but not yet completed.
    [[nodiscard]] std::size_t pending_requests() {
        std::lock_guard lock(mutex_);
        return requested_.size();
    }

    [[nodiscard]] std::size_t max_bytes() const noexcept { return max_bytes_; }

private:
    void request(std::uint64_t index) {
        if (requested_.count(index) != 0) {
            return;
        }
        requested_.insert(index);
        queue_.push_back(index);
        cv_.notify_one();
    }

    // Keeps `index` and the next `slots_ - 1` blocks in flight: the expected
    // blocks fit in max_bytes_, so prefetching does not force the awaited block
    // out of the cache.
    void prefetch(std::uint64_t index) {
        next_prefetch_ = std::max(next_prefetch_, index);
        const std::uint64_t end = index + slots_;
        while (next_prefetch_ < end && next_prefetch_ < archive_.blocks.size()) {
            request(next_prefetch_);
            ++next_prefetch_;
        }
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

            if (is_cancelled(cancel_)) {
                std::lock_guard lock(mutex_);
                stop_ = true;
                stop_status_ = {CoreError::kInterrupted, "extraction cancelled"};
                cv_.notify_all();
                return;
            }

            std::optional<Result<std::vector<std::byte>>> block;
            try {
                block.emplace(loader_ ? loader_(index) : load_block(archive_, index));
            } catch (const std::bad_alloc&) {
                fail_worker(index, {CoreError::kOutOfMemory});
                return;
            } catch (const std::exception&) {
                fail_worker(index, {CoreError::kIoError, "block loader failed"});
                return;
            }
            {
                std::lock_guard lock(mutex_);
                try {
                    if (!block->ok()) {
                        errors_.insert_or_assign(index, block->status());
                    } else {
                        cache_.insert(index, std::move(block->value()));
                    }
                    requested_.erase(index);
                } catch (const std::bad_alloc&) {
                    requested_.erase(index);
                    stop_ = true;
                    stop_status_ = {CoreError::kOutOfMemory};
                }
            }
            cv_.notify_all();
        }
    }

    void fail_startup(const Status& status) {
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
            stop_status_ = status;
        }
        cv_.notify_all();
        join();
        startup_status_ = status;
    }

    void fail_worker(std::uint64_t index, const Status& status) {
        {
            std::lock_guard lock(mutex_);
            requested_.erase(index);
            stop_ = true;
            stop_status_ = status;
        }
        cv_.notify_all();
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
    BlockLoader loader_;

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::uint64_t> queue_;
    std::set<std::uint64_t> requested_;
    BlockCache cache_;
    std::map<std::uint64_t, Status> errors_;
    std::shared_ptr<const std::vector<std::byte>> last_;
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

}  // namespace digamma::core::detail
