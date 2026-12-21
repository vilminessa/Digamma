// GPU rANS encode checked bit-for-bit against the CPU encoder, plus a batch
// throughput comparison on a full block.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "digamma/cuda/rans.hpp"
#include "rans_test_util.hpp"

using namespace rans_test;

namespace {

using digamma::cuda::copy_d2h;
using digamma::cuda::copy_h2d;
using digamma::cuda::DeviceBuffer;
using digamma::cuda::PinnedBuffer;
using digamma::cuda::RansEncodeInput;
using digamma::cuda::RansEncodeStats;
using digamma::cuda::RansTimings;
using digamma::cuda::RansWorkspace;

std::span<const RansEncodeInput> one_input(const RansEncodeInput& input) {
    return std::span<const RansEncodeInput>(&input, 1);
}

// Slot bound for one frame: header plus the worst case of two bytes per symbol.
std::size_t slot_capacity(std::uint32_t lanes, std::size_t symbols) {
    return 4 + 8 * lanes + 2 * symbols;
}

struct GpuEncode {
    std::vector<std::byte> bytes;  // only the part reported by bytes_out
    RansEncodeStats stats;
};

GpuEncode gpu_encode(const FrequencyTable& table, std::span<const std::byte> data,
                     std::uint32_t lanes) {
    RansEncodeInput input;
    input.symbols = data;
    input.out_offset = 0;
    std::vector<std::byte> payload(slot_capacity(lanes, data.size()));
    auto stream = Stream::create();
    REQUIRE(stream.ok());
    auto stats = digamma::cuda::rans_encode_frames(table.freq.data(), lanes, one_input(input),
                                                   payload, stream.value());
    REQUIRE(stats.ok());
    payload.resize(static_cast<std::size_t>(stats.value().bytes_out));
    return {std::move(payload), stats.value()};
}

void check_encode_matches_cpu(TableKind table_kind, DataKind data_kind, std::uint32_t lanes,
                              std::size_t size) {
    const FrequencyTable table = make_table(table_kind);
    const std::uint32_t seed = static_cast<std::uint32_t>(size * 2654435761u + lanes * 97u +
                                                         static_cast<unsigned>(data_kind));
    std::vector<std::byte> data = make_data(data_kind, size, seed);
    if (table_kind == TableKind::kSingle) {
        std::fill(data.begin(), data.end(), std::byte{0});  // only symbol 0 has a frequency
    }

    const EncodedFrame cpu = encode_frame(data, table, lanes);
    const GpuEncode gpu = gpu_encode(table, data, lanes);
    REQUIRE_EQ(gpu.stats.frames, std::uint64_t{1});
    REQUIRE_EQ(gpu.stats.symbols, std::uint64_t{size});
    REQUIRE_EQ(gpu.stats.bytes_out, static_cast<std::uint64_t>(cpu.bytes.size()));
    REQUIRE(gpu.bytes == cpu.bytes);
}

void check_gpu_encode_cpu_decode(TableKind table_kind, DataKind data_kind, std::uint32_t lanes,
                                 std::size_t size) {
    const FrequencyTable table = make_table(table_kind);
    std::vector<std::byte> data = make_data(data_kind, size, 7 + static_cast<unsigned>(size));
    if (table_kind == TableKind::kSingle) {
        std::fill(data.begin(), data.end(), std::byte{0});
    }

    const GpuEncode gpu = gpu_encode(table, data, lanes);
    EncodedFrame frame;
    frame.bytes = gpu.bytes;
    frame.lanes = lanes;
    frame.raw_size = static_cast<std::uint32_t>(size);
    const CpuDecode cpu = cpu_decode(frame, table);
    REQUIRE_EQ(cpu.status, Status::kOk);
    REQUIRE(cpu.output == data);
}

void check_cpu_encode_gpu_decode(TableKind table_kind, DataKind data_kind, std::uint32_t lanes,
                                 std::size_t size) {
    const FrequencyTable table = make_table(table_kind);
    std::vector<std::byte> data = make_data(data_kind, size, 11 + static_cast<unsigned>(size));
    if (table_kind == TableKind::kSingle) {
        std::fill(data.begin(), data.end(), std::byte{0});
    }

    const EncodedFrame frame = encode_frame(data, table, lanes);
    const RansFrameView view = gpu_view(frame, 0);
    std::vector<std::byte> output(size);
    const RansDecodeStats stats = gpu_decode(table, lanes, one_view(view), output);
    REQUIRE_EQ(stats.status, RansStatus::kOk);
    REQUIRE(output == data);
}

template <typename Function>
double best_seconds(Function&& function, int repeats = 3) {
    double best = 0.0;
    for (int repeat = 0; repeat < repeats; ++repeat) {
        const auto start = std::chrono::steady_clock::now();
        function();
        const auto stop = std::chrono::steady_clock::now();
        const double seconds = std::chrono::duration<double>(stop - start).count();
        if (repeat == 0 || seconds < best) {
            best = seconds;
        }
    }
    return best;
}

struct Measurement {
    double wall = 0.0;  // best wall-clock time of the call
    RansTimings timings;
};

// Runs function(&timings) several times and keeps the fastest wall time with
// its event timings.
template <typename Function>
Measurement measure(Function&& function, int repeats = 3) {
    Measurement best;
    for (int repeat = 0; repeat < repeats; ++repeat) {
        RansTimings timings;
        const auto start = std::chrono::steady_clock::now();
        function(&timings);
        const auto stop = std::chrono::steady_clock::now();
        const double wall = std::chrono::duration<double>(stop - start).count();
        if (repeat == 0 || wall < best.wall) {
            best.wall = wall;
            best.timings = timings;
        }
    }
    return best;
}

// Runs function(worker, index) over [0, count) split across `threads`
// std::thread workers. The worker id lets callers use per-thread scratch.
template <typename Function>
void parallel_for(std::size_t count, unsigned threads, Function&& function) {
    const std::size_t chunk = (count + threads - 1) / threads;
    std::vector<std::thread> workers;
    workers.reserve(threads);
    for (unsigned worker = 0; worker < threads; ++worker) {
        const std::size_t begin = std::min(count, worker * chunk);
        const std::size_t end = std::min(count, begin + chunk);
        if (begin == end) {
            break;
        }
        workers.emplace_back([&function, begin, end, worker]() {
            for (std::size_t index = begin; index < end; ++index) {
                function(worker, index);
            }
        });
    }
    for (std::thread& worker : workers) {
        worker.join();
    }
}

void benchmark_batch(std::size_t frame_count) {
    constexpr std::uint32_t lanes = 8;
    constexpr std::size_t frame_size = 64 * 1024;
    const FrequencyTable table = make_table(TableKind::kUniform);

    std::vector<std::vector<std::byte>> data;
    data.reserve(frame_count);
    for (std::size_t index = 0; index < frame_count; ++index) {
        data.push_back(make_data(DataKind::kRandom, frame_size,
                                 static_cast<std::uint32_t>(index * 31 + 5)));
    }

    // CPU-encoded frames are the input of the decode benchmark and the
    // expected bytes were verified by the round-trip tests above.
    std::vector<EncodedFrame> encoded;
    encoded.reserve(frame_count);
    for (const std::vector<std::byte>& frame_data : data) {
        encoded.push_back(encode_frame(frame_data, table, lanes));
    }

    std::vector<RansFrameView> views;
    views.reserve(frame_count);
    std::vector<std::byte> decoded(frame_count * frame_size);
    std::uint32_t offset = 0;
    for (const EncodedFrame& frame : encoded) {
        views.push_back(gpu_view(frame, offset));
        offset += frame.raw_size;
    }

    std::vector<RansEncodeInput> inputs;
    inputs.reserve(frame_count);
    std::uint32_t slot = 0;
    for (const std::vector<std::byte>& frame_data : data) {
        RansEncodeInput input;
        input.symbols = frame_data;
        input.out_offset = slot;
        inputs.push_back(input);
        slot += static_cast<std::uint32_t>(slot_capacity(lanes, frame_size));
    }
    std::vector<std::byte> payload(slot);

    auto stream = Stream::create();
    REQUIRE(stream.ok());

    // Before: the allocating overloads (a temporary workspace per call).
    const double gpu_decode_before = best_seconds([&]() {
        auto stats = digamma::cuda::rans_decode_frames(table.freq.data(), lanes, views, decoded,
                                                      stream.value());
        REQUIRE(stats.ok());
        REQUIRE_EQ(stats.value().status, RansStatus::kOk);
    });
    const double gpu_encode_before = best_seconds([&]() {
        auto stats = digamma::cuda::rans_encode_frames(table.freq.data(), lanes, inputs, payload,
                                                      stream.value());
        REQUIRE(stats.ok());
    });

    // After: one workspace reused by every call, with event timings.
    RansWorkspace workspace;
    {
        auto stats = digamma::cuda::rans_decode_frames(table.freq.data(), lanes, views, decoded,
                                                      stream.value(), workspace);
        REQUIRE(stats.ok());
    }
    {
        auto stats = digamma::cuda::rans_encode_frames(table.freq.data(), lanes, inputs, payload,
                                                      stream.value(), workspace);
        REQUIRE(stats.ok());
    }
    const Measurement gpu_decode = measure([&](RansTimings* timings) {
        auto stats = digamma::cuda::rans_decode_frames(table.freq.data(), lanes, views, decoded,
                                                      stream.value(), workspace, timings);
        REQUIRE(stats.ok());
        REQUIRE_EQ(stats.value().status, RansStatus::kOk);
    });
    const Measurement gpu_encode = measure([&](RansTimings* timings) {
        auto stats = digamma::cuda::rans_encode_frames(table.freq.data(), lanes, inputs, payload,
                                                      stream.value(), workspace, timings);
        REQUIRE(stats.ok());
    });

    // Block-size sweep on the same batch.
    const std::array<int, 3> sweep_blocks{128, 256, 512};
    std::array<Measurement, 3> sweep_decode;
    std::array<Measurement, 3> sweep_encode;
    for (std::size_t index = 0; index < sweep_blocks.size(); ++index) {
        REQUIRE(workspace.set_block_size(sweep_blocks[index]));
        sweep_decode[index] = measure([&](RansTimings* timings) {
            auto stats = digamma::cuda::rans_decode_frames(
                table.freq.data(), lanes, views, decoded, stream.value(), workspace, timings);
            REQUIRE(stats.ok());
            REQUIRE_EQ(stats.value().status, RansStatus::kOk);
        });
        sweep_encode[index] = measure([&](RansTimings* timings) {
            auto stats = digamma::cuda::rans_encode_frames(
                table.freq.data(), lanes, inputs, payload, stream.value(), workspace, timings);
            REQUIRE(stats.ok());
        });
    }
    REQUIRE(workspace.set_block_size(256));

    DecodeTable lut;
    REQUIRE_EQ(digamma::codec::rans::build_lut(table, digamma::codec::rans::kScale, lut),
               Status::kOk);
    std::vector<FrameView> parsed;
    parsed.reserve(frame_count);
    for (const EncodedFrame& frame : encoded) {
        parsed.push_back(parse_frame(frame));
    }
    std::vector<std::byte> scratch(frame_size);

    const double cpu_decode_one = best_seconds([&]() {
        for (const FrameView& frame : parsed) {
            REQUIRE_EQ(digamma::codec::rans::decode(frame.state, frame.lane_len, frame.payload,
                                                   frame.raw_size, lut,
                                                   digamma::codec::rans::kDefaultParams, lanes,
                                                   scratch),
                       Status::kOk);
        }
    });
    const double cpu_encode_one = best_seconds([&]() {
        for (const std::vector<std::byte>& frame_data : data) {
            EncoderOutput encoded_output;
            REQUIRE_EQ(digamma::codec::rans::encode(frame_data, table,
                                                    digamma::codec::rans::kDefaultParams, lanes,
                                                    encoded_output),
                       Status::kOk);
        }
    });

    // Worker threads never touch the shared test machinery: failures are
    // collected in a flag and asserted on the main thread.
    const unsigned threads = std::max(1u, std::thread::hardware_concurrency());
    std::vector<std::vector<std::byte>> scratches(threads,
                                                 std::vector<std::byte>(frame_size));
    std::atomic<bool> failed{false};
    const double cpu_decode_many = best_seconds([&]() {
        failed = false;
        parallel_for(frame_count, threads, [&](unsigned worker, std::size_t index) {
            const FrameView& frame = parsed[index];
            if (digamma::codec::rans::decode(frame.state, frame.lane_len, frame.payload,
                                            frame.raw_size, lut,
                                            digamma::codec::rans::kDefaultParams, lanes,
                                            scratches[worker]) != Status::kOk) {
                failed = true;
            }
        });
        REQUIRE(!failed);
    });
    const double cpu_encode_many = best_seconds([&]() {
        failed = false;
        parallel_for(frame_count, threads, [&](unsigned, std::size_t index) {
            EncoderOutput encoded_output;
            if (digamma::codec::rans::encode(data[index], table,
                                            digamma::codec::rans::kDefaultParams, lanes,
                                            encoded_output) != Status::kOk) {
                failed = true;
            }
        });
        REQUIRE(!failed);
    });

    const double total = static_cast<double>(frame_count) * frame_size;
    const auto gigabytes = [total](double seconds) { return total / seconds / 1e9; };
    const auto kernel_gigabytes = [total](const Measurement& measurement) {
        return measurement.timings.kernel_ms > 0.0
                   ? total / (measurement.timings.kernel_ms / 1000.0) / 1e9
                   : 0.0;
    };
    const double decode_e2e = gigabytes(gpu_decode.wall);
    const double encode_e2e = gigabytes(gpu_encode.wall);

    std::printf("[ INFO ] rANS batch: %zu frames x 64 KiB = %.1f MiB, lanes=8\n", frame_count,
                total / (1024.0 * 1024.0));
    std::printf("[ INFO ]   GPU decode e2e %.2f GB/s (before %.2f) | kernel-only %.2f GB/s "
                "[h2d %.2f ms, kernel %.2f ms, d2h %.2f ms]\n",
                decode_e2e, gigabytes(gpu_decode_before), kernel_gigabytes(gpu_decode),
                gpu_decode.timings.h2d_ms, gpu_decode.timings.kernel_ms,
                gpu_decode.timings.d2h_ms);
    std::printf("[ INFO ]   GPU encode e2e %.2f GB/s (before %.2f) | kernel-only %.2f GB/s "
                "[h2d %.2f ms, kernel %.2f ms, d2h %.2f ms]\n",
                encode_e2e, gigabytes(gpu_encode_before), kernel_gigabytes(gpu_encode),
                gpu_encode.timings.h2d_ms, gpu_encode.timings.kernel_ms,
                gpu_encode.timings.d2h_ms);
    for (std::size_t index = 0; index < sweep_blocks.size(); ++index) {
        std::printf("[ INFO ]   block=%3d: decode e2e %.2f / kernel %.2f GB/s | "
                    "encode e2e %.2f / kernel %.2f GB/s\n",
                    sweep_blocks[index], gigabytes(sweep_decode[index].wall),
                    kernel_gigabytes(sweep_decode[index]), gigabytes(sweep_encode[index].wall),
                    kernel_gigabytes(sweep_encode[index]));
    }
    std::printf("[ INFO ]   CPU decode 1T %.2f GB/s (GPU x%.1f) | CPU encode 1T %.2f GB/s "
                "(GPU x%.1f)\n",
                gigabytes(cpu_decode_one), decode_e2e / gigabytes(cpu_decode_one),
                gigabytes(cpu_encode_one), encode_e2e / gigabytes(cpu_encode_one));
    std::printf("[ INFO ]   CPU decode %uT %.2f GB/s (GPU x%.1f) | CPU encode %uT %.2f GB/s "
                "(GPU x%.1f)\n",
                threads, gigabytes(cpu_decode_many), decode_e2e / gigabytes(cpu_decode_many),
                threads, gigabytes(cpu_encode_many), encode_e2e / gigabytes(cpu_encode_many));
}

}  // namespace

TEST(cuda_rans_encode_matches_cpu) {
    if (!require_gpu(__func__)) {
        return;
    }
    for (const std::uint32_t lanes : {1u, 2u, 3u, 5u, 8u, 16u, 31u, 32u}) {
        std::vector<std::size_t> sizes{1, lanes, lanes + 1, 1000, 64 * 1024};
        std::sort(sizes.begin(), sizes.end());
        sizes.erase(std::unique(sizes.begin(), sizes.end()), sizes.end());
        for (const TableKind table : {TableKind::kUniform, TableKind::kSingle,
                                      TableKind::kSkewed}) {
            for (const DataKind data :
                 {DataKind::kRandom, DataKind::kText, DataKind::kZeros, DataKind::kMixed}) {
                for (const std::size_t size : sizes) {
                    check_encode_matches_cpu(table, data, lanes, size);
                }
            }
        }
    }
}

TEST(cuda_rans_cross_check) {
    if (!require_gpu(__func__)) {
        return;
    }
    for (const std::uint32_t lanes : {1u, 8u, 32u}) {
        for (const std::size_t size : {std::size_t{1}, std::size_t{1000},
                                       std::size_t{64 * 1024}}) {
            for (const TableKind table : {TableKind::kUniform, TableKind::kSkewed}) {
                check_gpu_encode_cpu_decode(table, DataKind::kRandom, lanes, size);
                check_cpu_encode_gpu_decode(table, DataKind::kText, lanes, size);
            }
        }
    }
}

TEST(cuda_rans_encode_deterministic) {
    if (!require_gpu(__func__)) {
        return;
    }
    const FrequencyTable table = make_table(TableKind::kSkewed);
    const std::vector<std::byte> data = make_data(DataKind::kMixed, 64 * 1024, 777);
    const GpuEncode first = gpu_encode(table, data, 8);
    const GpuEncode second = gpu_encode(table, data, 8);
    REQUIRE(first.bytes == second.bytes);
    REQUIRE_EQ(first.stats.bytes_out, second.stats.bytes_out);
}

TEST(cuda_rans_encode_multi_table) {
    if (!require_gpu(__func__)) {
        return;
    }
    constexpr std::uint32_t lanes = 8;
    const std::array<FrequencyTable, 3> tables{
        make_table(TableKind::kUniform), make_table(TableKind::kSkewed),
        make_table(TableKind::kSingle)};
    const std::vector<std::uint16_t> freq_all = concat_tables(tables);

    constexpr std::size_t frame_count = 9;
    std::vector<std::vector<std::byte>> data_frames;
    data_frames.reserve(frame_count);
    std::vector<RansEncodeInput> inputs;
    inputs.reserve(frame_count);
    std::vector<EncodedFrame> expected;
    expected.reserve(frame_count);
    std::uint32_t slot = 0;
    for (std::size_t index = 0; index < frame_count; ++index) {
        const std::uint32_t table = static_cast<std::uint32_t>(index % tables.size());
        data_frames.push_back(make_data(index % 2 == 0 ? DataKind::kRandom : DataKind::kText,
                                        1 + (index * 91) % 2000,
                                        static_cast<std::uint32_t>(index * 7 + 3)));
        if (table == 2) {
            std::fill(data_frames.back().begin(), data_frames.back().end(), std::byte{0});
        }
        expected.push_back(encode_frame(data_frames.back(), tables[table], lanes));
        RansEncodeInput input;
        input.symbols = data_frames.back();
        input.out_offset = slot;
        input.table_index = table;
        inputs.push_back(input);
        slot += static_cast<std::uint32_t>(slot_capacity(lanes, data_frames.back().size()));
    }

    std::vector<std::byte> payload(slot);
    auto stream = Stream::create();
    REQUIRE(stream.ok());
    auto stats = digamma::cuda::rans_encode_frames(freq_all.data(), 3, lanes, inputs, payload,
                                                   stream.value());
    REQUIRE(stats.ok());
    REQUIRE_EQ(stats.value().frames, static_cast<std::uint64_t>(frame_count));
    for (std::size_t index = 0; index < frame_count; ++index) {
        const std::span<const std::byte> frame_bytes(payload.data() + inputs[index].out_offset,
                                                    expected[index].bytes.size());
        REQUIRE(std::equal(frame_bytes.begin(), frame_bytes.end(), expected[index].bytes.begin()));
    }
}

TEST(cuda_rans_staging_experiment) {
    // Does staging bulk copies through pinned memory pay off? The h2d staging
    // costs an extra host memcpy and the d2h one an extra copy back, so both
    // are measured with the copy included.
    if (!require_gpu(__func__)) {
        return;
    }
    constexpr std::size_t bytes = 24u << 20;
    auto stream = Stream::create();
    REQUIRE(stream.ok());
    auto device = DeviceBuffer::allocate(bytes);
    REQUIRE(device.ok());
    std::vector<std::byte> pageable = make_data(DataKind::kRandom, bytes, 3);
    auto pinned = PinnedBuffer::allocate(bytes);
    REQUIRE(pinned.ok());

    const auto measure = [&](auto&& operation) {
        double best = 0.0;
        for (int repeat = 0; repeat < 5; ++repeat) {
            const auto start = std::chrono::steady_clock::now();
            operation();
            const auto stop = std::chrono::steady_clock::now();
            const double seconds = std::chrono::duration<double>(stop - start).count();
            if (repeat == 0 || seconds < best) {
                best = seconds;
            }
        }
        return best;
    };

    const double h2d_pageable = measure([&] {
        REQUIRE(copy_h2d(device.value().data(), pageable.data(), bytes).ok());
    });
    const double h2d_pinned = measure([&] {
        std::memcpy(pinned.value().data(), pageable.data(), bytes);
        REQUIRE(copy_h2d(device.value().data(), pinned.value().data(), bytes).ok());
    });
    const double d2h_pageable = measure([&] {
        REQUIRE(copy_d2h(device.value().data(), pageable.data(), bytes).ok());
    });
    const double d2h_pinned = measure([&] {
        REQUIRE(copy_d2h(device.value().data(), pinned.value().data(), bytes).ok());
        std::memcpy(pageable.data(), pinned.value().data(), bytes);
    });

    const auto rate = [](double seconds) { return static_cast<double>(bytes) / seconds / 1e9; };
    std::printf("[ INFO ] 24 MiB copy experiment: h2d pageable %.2f GB/s | h2d pinned+memcpy "
                "%.2f GB/s | d2h pageable %.2f GB/s | d2h pinned+memcpy %.2f GB/s\n",
                rate(h2d_pageable), rate(h2d_pinned), rate(d2h_pageable), rate(d2h_pinned));
}

TEST(cuda_rans_workspace_reuse) {
    if (!require_gpu(__func__)) {
        return;
    }
    const FrequencyTable table = make_table(TableKind::kUniform);
    const std::vector<std::byte> data = make_data(DataKind::kText, 4096, 3);
    const EncodedFrame frame = encode_frame(data, table, 8);
    const RansFrameView view = gpu_view(frame, 0);

    RansWorkspace workspace;
    REQUIRE_EQ(workspace.cached_device_bytes(), std::size_t{0});
    REQUIRE_EQ(workspace.cached_host_bytes(), std::size_t{0});
    REQUIRE_EQ(workspace.block_size(), 256);
    REQUIRE(!workspace.set_block_size(64));
    REQUIRE(workspace.set_block_size(512));
    REQUIRE_EQ(workspace.block_size(), 512);
    REQUIRE(workspace.set_block_size(256));

    auto stream = Stream::create();
    REQUIRE(stream.ok());
    std::vector<std::byte> output(data.size());
    const auto run = [&]() {
        auto stats = digamma::cuda::rans_decode_frames(table.freq.data(), 8, one_view(view),
                                                      output, stream.value(), workspace);
        REQUIRE(stats.ok());
        REQUIRE_EQ(stats.value().status, RansStatus::kOk);
        REQUIRE(output == data);
    };
    run();  // first call allocates
    const std::size_t device_bytes = workspace.cached_device_bytes();
    const std::size_t host_bytes = workspace.cached_host_bytes();
    REQUIRE(device_bytes > 0);
    REQUIRE(host_bytes > 0);
    run();  // second call must reuse instead of growing
    REQUIRE_EQ(workspace.cached_device_bytes(), device_bytes);
    REQUIRE_EQ(workspace.cached_host_bytes(), host_bytes);
}

TEST(cuda_rans_encode_multi_frame) {
    if (!require_gpu(__func__)) {
        return;
    }
    const FrequencyTable table = make_table(TableKind::kSkewed);
    constexpr std::uint32_t lanes = 8;
    const std::array<std::size_t, 4> sizes{100, 1, 5000, 64};

    // The inputs keep spans into these buffers, so they must outlive the call.
    std::vector<std::vector<std::byte>> data_frames;
    data_frames.reserve(sizes.size());
    std::vector<RansEncodeInput> inputs;
    std::vector<EncodedFrame> expected;
    std::uint32_t slot = 0;
    std::uint64_t expected_bytes = 0;
    for (std::size_t index = 0; index < sizes.size(); ++index) {
        data_frames.push_back(
            make_data(index % 2 == 0 ? DataKind::kRandom : DataKind::kText, sizes[index],
                      static_cast<std::uint32_t>(index * 19 + 1)));
        expected.push_back(encode_frame(data_frames.back(), table, lanes));
        RansEncodeInput input;
        input.symbols = data_frames.back();
        input.out_offset = slot;
        inputs.push_back(input);
        slot += static_cast<std::uint32_t>(slot_capacity(lanes, sizes[index]));
        expected_bytes += expected.back().bytes.size();
    }

    std::vector<std::byte> payload(slot);
    auto stream = Stream::create();
    REQUIRE(stream.ok());
    auto stats = digamma::cuda::rans_encode_frames(table.freq.data(), lanes, inputs, payload,
                                                   stream.value());
    REQUIRE(stats.ok());
    REQUIRE_EQ(stats.value().frames, static_cast<std::uint64_t>(inputs.size()));
    REQUIRE_EQ(stats.value().bytes_out, expected_bytes);

    for (std::size_t index = 0; index < expected.size(); ++index) {
        const std::span<const std::byte> frame_bytes(
            payload.data() + inputs[index].out_offset, expected[index].bytes.size());
        REQUIRE(std::equal(frame_bytes.begin(), frame_bytes.end(), expected[index].bytes.begin()));
    }
}

TEST(cuda_rans_encode_validation_errors) {
    // Argument validation runs before any CUDA call (a default Stream is the
    // null stream), so this test does not need a GPU.
    const FrequencyTable table = make_table(TableKind::kUniform);
    const std::vector<std::byte> data = make_data(DataKind::kRandom, 256, 5);
    Stream stream;
    std::vector<std::byte> payload(slot_capacity(4, data.size()));
    RansEncodeInput input;
    input.symbols = data;
    input.out_offset = 0;

    const auto call = [&](const std::uint16_t* freq, std::uint32_t lanes,
                          std::span<const RansEncodeInput> inputs, std::span<std::byte> out) {
        return digamma::cuda::rans_encode_frames(freq, lanes, inputs, out, stream);
    };

    // Empty batch is a successful no-op.
    REQUIRE(call(table.freq.data(), 4, {}, {}).ok());

    REQUIRE_EQ(call(nullptr, 4, one_input(input), payload).error(),
               digamma::core::ResourceError::kInvalidArgument);
    REQUIRE_EQ(call(table.freq.data(), 0, one_input(input), payload).error(),
               digamma::core::ResourceError::kInvalidArgument);
    REQUIRE_EQ(call(table.freq.data(), 33, one_input(input), payload).error(),
               digamma::core::ResourceError::kInvalidArgument);

    std::array<std::uint16_t, 256> bad_freq = table.freq;
    bad_freq[0] += 1;  // sum no longer 4096
    REQUIRE_EQ(call(bad_freq.data(), 4, one_input(input), payload).error(),
               digamma::core::ResourceError::kInvalidArgument);

    RansEncodeInput empty;
    REQUIRE_EQ(call(table.freq.data(), 4, one_input(empty), payload).error(),
               digamma::core::ResourceError::kInvalidArgument);

    // The worst case needs one more byte than provided.
    std::vector<std::byte> tight(slot_capacity(4, data.size()) - 1);
    REQUIRE_EQ(call(table.freq.data(), 4, one_input(input), tight).error(),
               digamma::core::ResourceError::kInvalidArgument);

    // Two frames packed at the same slot overlap.
    RansEncodeInput second = input;
    second.out_offset = 0;
    const std::array<RansEncodeInput, 2> overlapping{input, second};
    std::vector<std::byte> doubled(2 * slot_capacity(4, data.size()));
    REQUIRE_EQ(call(table.freq.data(), 4, overlapping, doubled).error(),
               digamma::core::ResourceError::kInvalidArgument);
}

TEST(cuda_rans_encode_zero_frequency) {
    if (!require_gpu(__func__)) {
        return;
    }
    FrequencyTable table = make_table(TableKind::kUniform);
    table.freq[0] = 0;
    table.freq[1] += 16;  // keep the sum at 4096
    digamma::codec::rans::build_cum(table.freq, table.cum);

    std::vector<std::byte> data = make_data(DataKind::kRandom, 1000, 9);
    data[0] = std::byte{0};  // symbol 0 now has no frequency

    RansEncodeInput input;
    input.symbols = data;
    std::vector<std::byte> payload(slot_capacity(8, data.size()));
    auto stream = Stream::create();
    REQUIRE(stream.ok());
    auto result = digamma::cuda::rans_encode_frames(table.freq.data(), 8, one_input(input),
                                                    payload, stream.value());
    REQUIRE(!result.ok());
    REQUIRE_EQ(result.error(), digamma::core::ResourceError::kInvalidArgument);
}

TEST(cuda_rans_batch_throughput) {
    if (!require_gpu(__func__)) {
        return;
    }
    benchmark_batch(64);   // 4 MiB: the nominal block
    benchmark_batch(384);  // 24 MiB: 384 frames as in the task description
}

