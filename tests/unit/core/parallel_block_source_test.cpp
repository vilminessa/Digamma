// Deterministic regression tests for the parallel extraction block pipeline
// (ParallelBlockSource). The deadlock being covered: a prefetched block the
// consumer is waiting for could be evicted by a later insertion, after which
// nobody requested it again and get() waited forever.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <thread>
#include <vector>

#include "parallel_block_source.hpp"
#include "test.hpp"

namespace {

using digamma::core::CoreError;
using digamma::core::Result;
using digamma::core::detail::BlockCache;
using digamma::core::detail::OpenedArchive;
using digamma::core::detail::ParallelBlockSource;

std::vector<std::byte> payload(std::size_t size, unsigned char value) {
    return std::vector<std::byte>(size, static_cast<std::byte>(value));
}

}  // namespace

TEST(block_cache_never_evicts_the_awaited_block) {
    // Two 64-byte slots: the awaited block must survive insertions that force
    // eviction, and the byte budget must still be respected.
    BlockCache cache(2 * 64);
    cache.await(0);
    cache.insert(0, payload(64, 0x00));
    cache.insert(1, payload(64, 0x01));
    REQUIRE(cache.contains(0));
    REQUIRE(cache.contains(1));

    cache.insert(2, payload(64, 0x02));
    REQUIRE(cache.contains(0));  // awaited: pinned
    REQUIRE(cache.contains(2));
    REQUIRE(!cache.contains(1));  // least recently used non-awaited block
    REQUIRE_EQ(cache.bytes(), std::size_t{128});
    REQUIRE_EQ(cache.size(), std::size_t{2});

    cache.insert(3, payload(64, 0x03));
    REQUIRE(cache.contains(0));
    REQUIRE(cache.contains(3));
    REQUIRE(!cache.contains(2));
    REQUIRE_EQ(cache.bytes(), std::size_t{128});

    // Once the wait is over the block is an ordinary LRU entry again.
    cache.clear_await();
    cache.insert(4, payload(64, 0x04));
    REQUIRE(!cache.contains(0));
    REQUIRE(cache.contains(3));
    REQUIRE(cache.contains(4));
    REQUIRE_EQ(cache.bytes(), std::size_t{128});
}

TEST(parallel_source_prefetches_only_the_cache_window) {
    OpenedArchive archive;
    constexpr std::size_t kBlocks = 16;
    constexpr std::size_t kBlockSize = 100;
    archive.blocks.resize(kBlocks);
    for (auto& block : archive.blocks) {
        block.uncompressed_size = static_cast<std::uint32_t>(kBlockSize);
    }

    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool loader_started = false;
    bool release = false;

    // One worker: slots_ = workers + 1 = 2, so the source may keep at most 2
    // blocks (200 bytes) outstanding. The old prefetch requested slots_ + 1.
    ParallelBlockSource source(
        archive, /*threads=*/1, nullptr,
        [&](std::uint64_t) -> Result<std::vector<std::byte>> {
            {
                std::lock_guard lock(gate_mutex);
                loader_started = true;
            }
            gate_cv.notify_all();
            std::unique_lock lock(gate_mutex);
            gate_cv.wait(lock, [&] { return release; });
            return payload(kBlockSize, 0x42);
        });

    std::optional<Result<std::span<const std::byte>>> result;
    std::thread consumer([&] { result.emplace(source.get(0)); });

    {
        std::unique_lock lock(gate_mutex);
        gate_cv.wait(lock, [&] { return loader_started; });
    }

    // The loader runs only after get() released the mutex into cv_.wait, so
    // the request window is already final and no block has completed yet.
    const std::size_t pending = source.pending_requests();
    const std::size_t max_bytes = source.max_bytes();

    {
        std::lock_guard lock(gate_mutex);
        release = true;
    }
    gate_cv.notify_all();
    consumer.join();

    REQUIRE(pending <= std::size_t{2});
    REQUIRE(pending * kBlockSize <= max_bytes);
    REQUIRE(result.has_value());
    REQUIRE(result->ok());
    REQUIRE_EQ(result->value().size(), kBlockSize);
    REQUIRE_EQ(source.pending_requests(), std::size_t{0});
}

TEST(parallel_source_full_pass_through_evicting_cache) {
    // One worker (slots_ = 2) and 8 blocks: blocks older than the 2-block
    // window are evicted while the consumer walks get(0..7). The awaited block
    // must stay pinned, otherwise the wait loses its wakeup and never returns.
    OpenedArchive archive;
    constexpr std::size_t kBlocks = 8;
    constexpr std::size_t kBlockSize = 64;
    archive.blocks.resize(kBlocks);
    for (auto& block : archive.blocks) {
        block.uncompressed_size = static_cast<std::uint32_t>(kBlockSize);
    }

    std::atomic_bool cancel{false};
    ParallelBlockSource source(
        archive, /*threads=*/1, &cancel,
        [](std::uint64_t index) -> Result<std::vector<std::byte>> {
            return payload(kBlockSize, static_cast<unsigned char>(index));
        });

    std::mutex done_mutex;
    std::condition_variable done_cv;
    bool done = false;
    std::uint64_t failed_block = kBlocks;
    CoreError failure = CoreError::kOk;

    std::thread consumer([&] {
        for (std::uint64_t index = 0; index < kBlocks; ++index) {
            const Result<std::span<const std::byte>> block = source.get(index);
            if (!block.ok()) {
                failed_block = index;
                failure = block.error();
                break;
            }
            if (block.value().size() != kBlockSize) {
                failed_block = index;
                failure = CoreError::kFormatError;
                break;
            }
            for (const std::byte value : block.value()) {
                if (value != static_cast<std::byte>(index)) {
                    failed_block = index;
                    failure = CoreError::kChecksumMismatch;
                    break;
                }
            }
            if (failed_block != kBlocks) {
                break;
            }
        }
        {
            std::lock_guard lock(done_mutex);
            done = true;
        }
        done_cv.notify_all();
    });

    // Watchdog: a regression must fail the test, not hang it forever. The
    // cancel flag asks the source to leave get(); if the old wait never wakes
    // up, the hard exit still turns the hang into a failure.
    bool finished = false;
    {
        std::unique_lock lock(done_mutex);
        finished = done_cv.wait_for(lock, std::chrono::seconds(10), [&] { return done; });
    }
    if (!finished) {
        cancel.store(true);
        std::unique_lock lock(done_mutex);
        finished = done_cv.wait_for(lock, std::chrono::milliseconds(500), [&] { return done; });
    }
    if (!finished) {
        std::fprintf(stderr,
                     "parallel_source_full_pass_through_evicting_cache: timed out (deadlock)\n");
        std::fflush(stderr);
        std::_Exit(1);
    }
    consumer.join();

    REQUIRE(finished);
    REQUIRE_EQ(failed_block, std::uint64_t{kBlocks});
    REQUIRE_EQ(failure, CoreError::kOk);
    REQUIRE_EQ(source.pending_requests(), std::size_t{0});
}

TEST(parallel_source_reports_loader_exceptions) {
    OpenedArchive archive;
    constexpr std::size_t kBlocks = 2;
    archive.blocks.resize(kBlocks);
    for (auto& block : archive.blocks) {
        block.uncompressed_size = 64;
    }

    {
        ParallelBlockSource source(archive, /*threads=*/1, nullptr,
                                    [](std::uint64_t) -> Result<std::vector<std::byte>> {
                                        throw std::bad_alloc();
                                    });
        const Result<std::span<const std::byte>> block = source.get(0);
        REQUIRE(!block.ok());
        REQUIRE_EQ(block.error(), CoreError::kOutOfMemory);
    }
    {
        ParallelBlockSource source(archive, /*threads=*/1, nullptr,
                                    [](std::uint64_t) -> Result<std::vector<std::byte>> {
                                        throw std::runtime_error("loader failed");
                                    });
        const Result<std::span<const std::byte>> block = source.get(0);
        REQUIRE(!block.ok());
        REQUIRE_EQ(block.error(), CoreError::kIoError);
    }
}

TEST(parallel_source_reports_the_lowest_block_error_and_keeps_data_separate) {
    OpenedArchive archive;
    constexpr std::size_t kBlocks = 4;
    constexpr std::size_t kBlockSize = 64;
    archive.blocks.resize(kBlocks);
    for (auto& block : archive.blocks) {
        block.uncompressed_size = static_cast<std::uint32_t>(kBlockSize);
    }

    ParallelBlockSource source(
        archive, /*threads=*/4, nullptr,
        [&](std::uint64_t index) -> Result<std::vector<std::byte>> {
            if (index == 0 || index == 1) {
                return Result<std::vector<std::byte>>{CoreError::kChecksumMismatch,
                                                       "block " + std::to_string(index)};
            }
            return payload(kBlockSize, static_cast<unsigned char>(index));
        });

    const Result<std::span<const std::byte>> first = source.get(0);
    REQUIRE(!first.ok());
    REQUIRE_EQ(first.error(), CoreError::kChecksumMismatch);
    REQUIRE_EQ(first.message(), std::string("block 0"));

    // The per-block failure is surfaced when the loop reaches that block:
    // the lowest block index wins, even though block 1 also fails.
    const Result<std::span<const std::byte>> second = source.get(1);
    REQUIRE(!second.ok());
    REQUIRE_EQ(second.error(), CoreError::kChecksumMismatch);
    REQUIRE_EQ(second.message(), std::string("block 1"));

    for (std::uint64_t index = 2; index < kBlocks; ++index) {
        const Result<std::span<const std::byte>> block = source.get(index);
        REQUIRE(block.ok());
        REQUIRE_EQ(block.value().size(), kBlockSize);
        REQUIRE_EQ(block.value()[0], static_cast<std::byte>(index));
        REQUIRE(source.loaded_new());
    }
}
