// Backend seam tests: the rANS stage can be handed to a backend, the job
// mirrors the frame directory, and every fallback rule holds.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <thread>
#include <vector>

#include "dglz_test_support.hpp"
#include "digamma/codec/dglz/backend.hpp"
#include "digamma/codec/dglz/dglz.hpp"

namespace {

using dglz_test::compress_ok;
using dglz_test::Config;
using dglz_test::decompress;
using dglz_test::decompress_ok;
using dglz_test::layout_of;
using dglz_test::load_u32;
using dglz_test::mixed_bytes;
using dglz_test::Status;
using digamma::codec::dglz::make_cpu_rans_backend;
using digamma::codec::dglz::RansBackend;
using digamma::codec::dglz::RansBackendError;
using digamma::codec::dglz::RansBackendMetrics;
using digamma::codec::dglz::RansDecodeJob;
using digamma::codec::dglz::RansDecodeOutcome;
using digamma::codec::dglz::RansFrameJob;

// Records the job and then behaves as configured.
class FakeBackend final : public RansBackend {
public:
    enum class Mode {
        kDelegate,     // run the CPU backend on the same job
        kDecline,      // kDeclined: the caller must fall back
        kDeviceError,  // kDeviceError: the caller must fall back
        kDataError,    // kOk with a bad data status: no fallback
    };

    struct RecordedFrame {
        std::uint32_t stream = 0;
        std::uint32_t raw_size = 0;
        std::uint32_t out_offset = 0;
        std::size_t frame_size = 0;
    };

    explicit FakeBackend(Mode mode) : mode_(mode), cpu_(make_cpu_rans_backend()) {}

    [[nodiscard]] const char* name() const noexcept override {
        return "fake";
    }

    [[nodiscard]] RansDecodeOutcome decode(const RansDecodeJob& job, std::span<std::byte> out) override {
        ++calls;
        lanes = job.lanes;
        total_raw = job.total_raw;
        table_count = job.tables.size();
        frames.clear();
        for (const RansFrameJob& frame : job.frames) {
            frames.push_back(
                RecordedFrame{frame.stream, frame.raw_size, frame.out_offset, frame.frame.size()});
        }
        switch (mode_) {
            case Mode::kDelegate:
                return cpu_->decode(job, out);
            case Mode::kDecline:
                return {RansBackendError::kDeclined, Status::kOk};
            case Mode::kDeviceError:
                return {RansBackendError::kDeviceError, Status::kOk};
            case Mode::kDataError:
                return {RansBackendError::kOk, Status::kTruncated};
        }
        return {RansBackendError::kDeclined, Status::kOk};
    }

    [[nodiscard]] RansBackendMetrics take_metrics() noexcept override {
        return {};
    }

    std::size_t calls = 0;
    std::uint32_t lanes = 0;
    std::uint64_t total_raw = 0;
    std::size_t table_count = 0;
    std::vector<RecordedFrame> frames;

private:
    Mode mode_;
    std::unique_ptr<RansBackend> cpu_;
};

// Config that always tries the backend.
Config accelerated_config(RansBackend* backend) {
    Config config;
    config.rans_backend = backend;
    config.min_accel_payload = 0;
    config.min_accel_raw = 0;
    return config;
}

}  // namespace

TEST(seam_job_matches_the_directory) {
    const std::vector<std::byte> data = mixed_bytes();
    const std::vector<std::byte> payload = compress_ok(data, Config{});
    const auto layout = layout_of(payload);

    FakeBackend fake(FakeBackend::Mode::kDelegate);
    const std::vector<std::byte> decoded =
        decompress_ok(payload, static_cast<std::uint32_t>(data.size()), accelerated_config(&fake));
    REQUIRE(decoded == data);
    REQUIRE_EQ(fake.calls, std::size_t{1});
    REQUIRE_EQ(fake.lanes, std::uint32_t{8});
    REQUIRE_EQ(fake.table_count, std::size_t{6});

    // The frames are the non-empty directory records, in order, with
    // contiguous output offsets and the frame size from the directory.
    std::vector<FakeBackend::RecordedFrame> expected;
    std::uint32_t offset = 0;
    std::size_t entry = 0;
    for (std::size_t stream = 0; stream < 6; ++stream) {
        if ((layout.stream_mask & static_cast<std::uint8_t>(1u << stream)) == 0) {
            continue;
        }
        for (std::uint32_t segment = 0; segment < layout.num_segments; ++segment) {
            const std::uint32_t raw = load_u32(payload, layout.directory_offset + entry * 8);
            const std::uint32_t comp = load_u32(payload, layout.directory_offset + entry * 8 + 4);
            ++entry;
            if (raw == 0) {
                REQUIRE_EQ(comp, 0u);
                continue;
            }
            expected.push_back(
                FakeBackend::RecordedFrame{static_cast<std::uint32_t>(stream), raw, offset, comp});
            offset += raw;
        }
    }
    REQUIRE(!expected.empty());
    REQUIRE_EQ(fake.frames.size(), expected.size());
    for (std::size_t index = 0; index < expected.size(); ++index) {
        REQUIRE_EQ(fake.frames[index].stream, expected[index].stream);
        REQUIRE_EQ(fake.frames[index].raw_size, expected[index].raw_size);
        REQUIRE_EQ(fake.frames[index].out_offset, expected[index].out_offset);
        REQUIRE_EQ(fake.frames[index].frame_size, expected[index].frame_size);
    }
    REQUIRE_EQ(fake.total_raw, static_cast<std::uint64_t>(offset));
}

TEST(seam_delegate_matches_the_cpu_path) {
    const std::vector<std::byte> data = mixed_bytes();
    const std::vector<std::byte> payload = compress_ok(data, Config{});
    FakeBackend fake(FakeBackend::Mode::kDelegate);
    REQUIRE(decompress_ok(payload, static_cast<std::uint32_t>(data.size()), accelerated_config(&fake)) ==
            decompress_ok(payload, static_cast<std::uint32_t>(data.size()), Config{}));
}

TEST(seam_declined_falls_back) {
    const std::vector<std::byte> data = mixed_bytes();
    const std::vector<std::byte> payload = compress_ok(data, Config{});
    FakeBackend fake(FakeBackend::Mode::kDecline);
    REQUIRE(decompress_ok(payload, static_cast<std::uint32_t>(data.size()), accelerated_config(&fake)) == data);
    REQUIRE_EQ(fake.calls, std::size_t{1});
}

TEST(seam_device_error_falls_back) {
    const std::vector<std::byte> data = mixed_bytes();
    const std::vector<std::byte> payload = compress_ok(data, Config{});
    FakeBackend fake(FakeBackend::Mode::kDeviceError);
    REQUIRE(decompress_ok(payload, static_cast<std::uint32_t>(data.size()), accelerated_config(&fake)) == data);
    REQUIRE_EQ(fake.calls, std::size_t{1});
}

TEST(seam_data_error_is_propagated_without_fallback) {
    const std::vector<std::byte> data = mixed_bytes();
    const std::vector<std::byte> payload = compress_ok(data, Config{});
    FakeBackend fake(FakeBackend::Mode::kDataError);
    const auto result = decompress(payload, static_cast<std::uint32_t>(data.size()), accelerated_config(&fake));
    // The CPU path would succeed, so kTruncated proves there was no retry.
    REQUIRE_EQ(result.status, Status::kTruncated);
    REQUIRE_EQ(fake.calls, std::size_t{1});
}

TEST(seam_thresholds_skip_the_backend) {
    const std::vector<std::byte> data = mixed_bytes();
    const std::vector<std::byte> payload = compress_ok(data, Config{});
    const std::uint32_t size = static_cast<std::uint32_t>(data.size());
    FakeBackend fake(FakeBackend::Mode::kDelegate);

    Config config = accelerated_config(&fake);
    config.min_accel_payload = static_cast<std::uint32_t>(payload.size()) + 1;
    REQUIRE(decompress_ok(payload, size, config) == data);
    REQUIRE_EQ(fake.calls, std::size_t{0});

    config = accelerated_config(&fake);
    config.min_accel_raw = 1ull << 40;
    REQUIRE(decompress_ok(payload, size, config) == data);
    REQUIRE_EQ(fake.calls, std::size_t{0});

    // Exactly at the threshold the backend runs.
    config = accelerated_config(&fake);
    config.min_accel_payload = static_cast<std::uint32_t>(payload.size());
    REQUIRE(decompress_ok(payload, size, config) == data);
    REQUIRE_EQ(fake.calls, std::size_t{1});
}

TEST(seam_cpu_backend_metrics) {
    const std::vector<std::byte> data = mixed_bytes();
    const std::vector<std::byte> payload = compress_ok(data, Config{});
    const std::unique_ptr<RansBackend> cpu = make_cpu_rans_backend();
    REQUIRE(decompress_ok(payload, static_cast<std::uint32_t>(data.size()), accelerated_config(cpu.get())) == data);

    const RansBackendMetrics metrics = cpu->take_metrics();
    REQUIRE_EQ(metrics.calls, std::uint64_t{1});
    REQUIRE_EQ(metrics.accelerated_calls, std::uint64_t{1});
    REQUIRE(metrics.frames > 0);
    REQUIRE(metrics.raw_bytes > 0);
    REQUIRE_EQ(metrics.h2d_ns, std::uint64_t{0});
    REQUIRE_EQ(metrics.kernel_ns, std::uint64_t{0});
    REQUIRE_EQ(metrics.d2h_ns, std::uint64_t{0});

    // take_metrics() resets the counters.
    const RansBackendMetrics again = cpu->take_metrics();
    REQUIRE_EQ(again.calls, std::uint64_t{0});
    REQUIRE_EQ(again.frames, std::uint64_t{0});
}

TEST(seam_cpu_backend_is_thread_safe) {
    // Parallel extraction workers share one CPU backend instance: concurrent
    // decode() calls must not corrupt each other's LUTs or output, and every
    // call must be counted exactly once.
    const std::vector<std::byte> data = mixed_bytes();
    const std::vector<std::byte> payload = compress_ok(data, Config{});
    const std::uint32_t size = static_cast<std::uint32_t>(data.size());
    const std::unique_ptr<RansBackend> cpu = make_cpu_rans_backend();
    REQUIRE(cpu != nullptr);

    constexpr unsigned kThreads = 4;
    constexpr unsigned kRepeats = 4;
    Config config;
    config.rans_backend = cpu.get();
    config.min_accel_payload = 0;
    config.min_accel_raw = 0;

    std::vector<std::vector<Status>> statuses(
        kThreads, std::vector<Status>(kRepeats, Status::kInvalid));
    std::vector<std::vector<std::vector<std::byte>>> outputs(
        kThreads, std::vector<std::vector<std::byte>>(kRepeats));
    std::atomic<unsigned> ready{0};
    std::atomic<bool> start{false};
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (unsigned worker = 0; worker < kThreads; ++worker) {
        workers.emplace_back([&, worker]() {
            ready.fetch_add(1, std::memory_order_release);
            while (!start.load(std::memory_order_acquire)) {
            }
            for (unsigned repeat = 0; repeat < kRepeats; ++repeat) {
                const auto result = decompress(payload, size, config);
                statuses[worker][repeat] = result.status;
                outputs[worker][repeat] = result.bytes;
            }
        });
    }
    while (ready.load(std::memory_order_acquire) != kThreads) {
    }
    start.store(true, std::memory_order_release);
    for (std::thread& worker : workers) {
        worker.join();
    }

    const RansBackendMetrics metrics = cpu->take_metrics();
    REQUIRE_EQ(metrics.calls, std::uint64_t{kThreads} * kRepeats);
    REQUIRE_EQ(metrics.accelerated_calls, std::uint64_t{kThreads} * kRepeats);
    for (unsigned worker = 0; worker < kThreads; ++worker) {
        for (unsigned repeat = 0; repeat < kRepeats; ++repeat) {
            REQUIRE_EQ(statuses[worker][repeat], Status::kOk);
            REQUIRE(outputs[worker][repeat] == data);
        }
    }
}
