// Thread-safety of the CPU reference backends: parallel extraction workers
// share one backend instance (the codec context keeps one object per process),
// so concurrent calls on the same instance must produce correct output and
// account for every call in the metrics.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "dglz2_test_support.hpp"
#include "digamma/codec/dglz2/backend.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"

namespace {

using digamma::codec::dglz2::Backend;
using digamma::codec::dglz2::BackendError;
using digamma::codec::dglz2::BlockBackend;
using digamma::codec::dglz2::BlockDecodeJob;
using digamma::codec::dglz2::BlockMetrics;
using digamma::codec::dglz2::CodecParams;
using dglz2_test::Config;
using digamma::codec::dglz2::kMaxBlockSize;
using digamma::codec::dglz2::Metrics;
using digamma::codec::dglz2::ParseBackend;
using digamma::codec::dglz2::ParseJob;
using digamma::codec::dglz2::ParseMetrics;
using digamma::codec::dglz2::ParseOptions;
using digamma::codec::dglz2::Status;
using digamma::codec::dglz2::Token;

constexpr unsigned kThreads = 4;
constexpr unsigned kRepeats = 4;

struct TestPayload {
    std::vector<std::byte> data;
    std::vector<std::byte> payload;
    CodecParams params;
};

std::vector<TestPayload> make_payloads() {
    std::vector<TestPayload> out;
    {
        Config config;
        TestPayload item;
        item.data = dglz2_test::text_bytes(6000);
        item.payload = dglz2_test::compress_ok(item.data, config);
        item.params = dglz2_test::params_of(config);
        out.push_back(std::move(item));
    }
    {
        // Forces LIT context modelling so the shared LitModel and decoded
        // literal buffer are exercised too.
        Config config;
        config.lit_ctx_bits = 3;
        config.adaptive = false;
        TestPayload item;
        item.data = dglz2_test::json_bytes();
        item.payload = dglz2_test::compress_ok(item.data, config);
        item.params = dglz2_test::params_of(config);
        out.push_back(std::move(item));
    }
    return out;
}

// Starts `threads` workers simultaneously; each runs its own range.
template <typename Function>
void run_parallel(unsigned threads, Function&& function) {
    std::atomic<unsigned> ready{0};
    std::atomic<bool> start{false};
    std::vector<std::thread> workers;
    workers.reserve(threads);
    for (unsigned worker = 0; worker < threads; ++worker) {
        workers.emplace_back([&, worker]() {
            ready.fetch_add(1, std::memory_order_release);
            while (!start.load(std::memory_order_acquire)) {
            }
            function(worker);
        });
    }
    while (ready.load(std::memory_order_acquire) != threads) {
    }
    start.store(true, std::memory_order_release);
    for (std::thread& worker : workers) {
        worker.join();
    }
}

}  // namespace

TEST(cpu_block_backend_is_thread_safe) {
    const std::unique_ptr<BlockBackend> backend =
        digamma::codec::dglz2::make_cpu_block_backend();
    REQUIRE(backend != nullptr);
    const std::vector<TestPayload> payloads = make_payloads();

    const std::size_t calls_per_thread = kRepeats * payloads.size();
    const std::uint64_t expected_calls = static_cast<std::uint64_t>(kThreads) * calls_per_thread;
    std::uint64_t expected_raw = 0;
    for (const TestPayload& item : payloads) {
        expected_raw += static_cast<std::uint64_t>(kThreads) * kRepeats * item.data.size();
    }

    std::vector<std::vector<BackendError>> errors(
        kThreads, std::vector<BackendError>(calls_per_thread, BackendError::kDeclined));
    std::vector<std::vector<Status>> statuses(
        kThreads, std::vector<Status>(calls_per_thread, Status::kInvalid));
    std::vector<std::vector<std::vector<std::byte>>> outputs(
        kThreads, std::vector<std::vector<std::byte>>(calls_per_thread));

    run_parallel(kThreads, [&](unsigned worker) {
        for (unsigned repeat = 0; repeat < kRepeats; ++repeat) {
            for (std::size_t index = 0; index < payloads.size(); ++index) {
                const TestPayload& item = payloads[index];
                const std::size_t call = repeat * payloads.size() + index;
                std::vector<std::byte> out(item.data.size());
                std::array<Status, 1> status{Status::kInvalid};
                const BlockDecodeJob job{item.payload,
                                          static_cast<std::uint32_t>(item.data.size()),
                                          kMaxBlockSize, item.params, 0};
                errors[worker][call] = backend->decode(
                    std::span<const BlockDecodeJob>(&job, 1), out, status);
                statuses[worker][call] = status[0];
                outputs[worker][call] = std::move(out);
            }
        }
    });

    const BlockMetrics metrics = backend->take_metrics();
    REQUIRE_EQ(metrics.calls, expected_calls);
    REQUIRE_EQ(metrics.accelerated_blocks, expected_calls);
    REQUIRE_EQ(metrics.raw_bytes, expected_raw);
    for (unsigned worker = 0; worker < kThreads; ++worker) {
        for (std::size_t call = 0; call < calls_per_thread; ++call) {
            REQUIRE_EQ(errors[worker][call], BackendError::kOk);
            REQUIRE_EQ(statuses[worker][call], Status::kOk);
            REQUIRE(outputs[worker][call] == payloads[call % payloads.size()].data);
        }
    }
}

TEST(cpu_entropy_backend_is_thread_safe) {
    const std::unique_ptr<Backend> backend =
        digamma::codec::dglz2::make_cpu_entropy_backend();
    REQUIRE(backend != nullptr);
    const std::vector<TestPayload> payloads = make_payloads();

    const std::size_t calls_per_thread = kRepeats * payloads.size();
    const std::uint64_t expected_calls = static_cast<std::uint64_t>(kThreads) * calls_per_thread;

    std::vector<std::vector<Status>> statuses(
        kThreads, std::vector<Status>(calls_per_thread, Status::kInvalid));
    std::vector<std::vector<std::vector<std::byte>>> outputs(
        kThreads, std::vector<std::vector<std::byte>>(calls_per_thread));

    run_parallel(kThreads, [&](unsigned worker) {
        for (unsigned repeat = 0; repeat < kRepeats; ++repeat) {
            for (std::size_t index = 0; index < payloads.size(); ++index) {
                const TestPayload& item = payloads[index];
                const std::size_t call = repeat * payloads.size() + index;
                const digamma::codec::dglz2::Result result = digamma::codec::dglz2::decompress(
                    item.payload, static_cast<std::uint32_t>(item.data.size()), item.params,
                    kMaxBlockSize, backend.get());
                statuses[worker][call] = result.status;
                outputs[worker][call] = result.bytes;
            }
        }
    });

    const Metrics metrics = backend->take_metrics();
    REQUIRE_EQ(metrics.calls, expected_calls);
    REQUIRE_EQ(metrics.accelerated_calls, expected_calls);
    for (unsigned worker = 0; worker < kThreads; ++worker) {
        for (std::size_t call = 0; call < calls_per_thread; ++call) {
            REQUIRE_EQ(statuses[worker][call], Status::kOk);
            REQUIRE(outputs[worker][call] == payloads[call % payloads.size()].data);
        }
    }
}

TEST(cpu_parse_backend_is_thread_safe) {
    const std::unique_ptr<ParseBackend> backend =
        digamma::codec::dglz2::make_cpu_parse_backend();
    REQUIRE(backend != nullptr);
    const std::vector<std::byte> data = dglz2_test::text_bytes(4096);
    const ParseOptions options;
    const std::size_t expected_tokens =
        digamma::codec::dglz2::parse(data, options).size();
    REQUIRE(expected_tokens > 0);

    const std::uint64_t expected_calls = static_cast<std::uint64_t>(kThreads) * kRepeats;
    std::vector<std::vector<Status>> statuses(
        kThreads, std::vector<Status>(kRepeats, Status::kInvalid));
    std::vector<std::vector<std::size_t>> token_counts(
        kThreads, std::vector<std::size_t>(kRepeats, 0));

    run_parallel(kThreads, [&](unsigned worker) {
        for (unsigned repeat = 0; repeat < kRepeats; ++repeat) {
            ParseJob job;
            job.data = data;
            job.options = options;
            std::vector<Token> tokens;
            const digamma::codec::dglz2::ParseOutcome outcome = backend->parse(job, tokens);
            statuses[worker][repeat] = outcome.status;
            token_counts[worker][repeat] = tokens.size();
        }
    });

    const ParseMetrics metrics = backend->take_metrics();
    REQUIRE_EQ(metrics.calls, expected_calls);
    REQUIRE_EQ(metrics.accelerated_calls, expected_calls);
    REQUIRE_EQ(metrics.bytes, expected_calls * static_cast<std::uint64_t>(data.size()));
    REQUIRE_EQ(metrics.tokens, expected_calls * static_cast<std::uint64_t>(expected_tokens));
    for (unsigned worker = 0; worker < kThreads; ++worker) {
        for (unsigned repeat = 0; repeat < kRepeats; ++repeat) {
            REQUIRE_EQ(statuses[worker][repeat], Status::kOk);
            REQUIRE_EQ(token_counts[worker][repeat], expected_tokens);
        }
    }
}
