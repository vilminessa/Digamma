// GPU rANS decode checked bit-for-bit against the CPU decoder.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <utility>
#include <vector>

#include "rans_test_util.hpp"

using namespace rans_test;

namespace {

void check_roundtrip(TableKind table_kind, DataKind data_kind, std::uint32_t lanes,
                     std::size_t size) {
    const FrequencyTable table = make_table(table_kind);
    const std::uint32_t seed = static_cast<std::uint32_t>(size * 1315423911u + lanes * 2654435761u +
                                                         static_cast<unsigned>(data_kind));
    std::vector<std::byte> data = make_data(data_kind, size, seed);
    if (table_kind == TableKind::kSingle) {
        // Only symbol 0 has a frequency, so the input must be all zeros.
        std::fill(data.begin(), data.end(), std::byte{0});
    }

    const EncodedFrame frame = encode_frame(data, table, lanes);
    const CpuDecode cpu = cpu_decode(frame, table);
    REQUIRE_EQ(cpu.status, Status::kOk);
    REQUIRE(cpu.output == data);

    const RansFrameView view = gpu_view(frame, 0);
    std::vector<std::byte> output(size);
    const RansDecodeStats stats = gpu_decode(table, lanes, one_view(view), output);
    REQUIRE_EQ(stats.status, RansStatus::kOk);
    REQUIRE_EQ(stats.frames, std::uint64_t{1});
    REQUIRE_EQ(stats.symbols, std::uint64_t{size});
    REQUIRE_EQ(stats.bytes_out, std::uint64_t{size});
    REQUIRE_EQ(stats.failed_frames, std::uint64_t{0});
    REQUIRE(output == cpu.output);
}

void check_status_matches_cpu(const EncodedFrame& frame, const FrequencyTable& table,
                              Status expected) {
    const CpuDecode cpu = cpu_decode(frame, table);
    REQUIRE_EQ(cpu.status, expected);

    const RansFrameView view = gpu_view(frame, 0);
    std::vector<std::byte> output(frame.raw_size);
    const RansDecodeStats stats = gpu_decode(table, frame.lanes, one_view(view), output);
    REQUIRE_EQ(stats.status, map_status(cpu.status));
    REQUIRE_EQ(stats.failed_frames, std::uint64_t{1});
    REQUIRE_EQ(stats.bytes_out, std::uint64_t{0});
}

}  // namespace

TEST(cuda_rans_roundtrip_matrix) {
    if (!require_gpu(__func__)) {
        return;
    }
    for (const std::uint32_t lanes : {1u, 2u, 3u, 5u, 8u, 16u, 32u}) {
        std::vector<std::size_t> sizes{1, lanes - 1, lanes, lanes + 1, 1000, 64 * 1024,
                                       1u << 20};
        std::sort(sizes.begin(), sizes.end());
        sizes.erase(std::unique(sizes.begin(), sizes.end()), sizes.end());
        sizes.erase(std::remove(sizes.begin(), sizes.end(), 0), sizes.end());

        for (const TableKind table : {TableKind::kUniform, TableKind::kSingle,
                                      TableKind::kSkewed}) {
            for (const DataKind data : {DataKind::kRandom, DataKind::kText, DataKind::kZeros,
                                        DataKind::kMixed}) {
                for (const std::size_t size : sizes) {
                    check_roundtrip(table, data, lanes, size);
                }
            }
        }
    }
}

TEST(cuda_rans_multi_frame_batch) {
    if (!require_gpu(__func__)) {
        return;
    }
    const FrequencyTable table = make_table(TableKind::kSkewed);
    constexpr std::uint32_t lanes = 8;
    const std::array<std::size_t, 4> sizes{100, 1, 5000, 64};

    std::vector<EncodedFrame> frames;
    std::vector<RansFrameView> views;
    std::vector<std::byte> expected;
    std::uint32_t offset = 0;
    for (std::size_t index = 0; index < sizes.size(); ++index) {
        const std::vector<std::byte> data =
            make_data(index % 2 == 0 ? DataKind::kRandom : DataKind::kMixed, sizes[index],
                      static_cast<std::uint32_t>(index * 17 + 3));
        frames.push_back(encode_frame(data, table, lanes));
        const CpuDecode cpu = cpu_decode(frames.back(), table);
        REQUIRE_EQ(cpu.status, Status::kOk);
        expected.insert(expected.end(), cpu.output.begin(), cpu.output.end());
        views.push_back(gpu_view(frames.back(), offset));
        offset += static_cast<std::uint32_t>(sizes[index]);
    }

    std::vector<std::byte> output(expected.size());
    const RansDecodeStats stats = gpu_decode(table, lanes, views, output);
    REQUIRE_EQ(stats.status, RansStatus::kOk);
    REQUIRE_EQ(stats.frames, std::uint64_t{views.size()});
    REQUIRE_EQ(stats.symbols, std::uint64_t{expected.size()});
    REQUIRE_EQ(stats.bytes_out, std::uint64_t{expected.size()});
    REQUIRE(output == expected);
}

TEST(cuda_rans_multi_table_batch) {
    if (!require_gpu(__func__)) {
        return;
    }
    constexpr std::uint32_t lanes = 8;
    const std::array<FrequencyTable, 3> tables{
        make_table(TableKind::kUniform), make_table(TableKind::kSkewed),
        make_table(TableKind::kSingle)};
    const std::vector<std::uint16_t> freq_all = concat_tables(tables);

    constexpr std::size_t frame_count = 12;
    std::vector<EncodedFrame> frames;
    std::vector<RansFrameView> views;
    frames.reserve(frame_count);
    views.reserve(frame_count);
    std::vector<std::byte> expected;
    std::uint32_t offset = 0;
    for (std::size_t index = 0; index < frame_count; ++index) {
        const std::uint32_t table = static_cast<std::uint32_t>(index % tables.size());
        const std::size_t size = 1 + (index * 137) % 3000;
        std::vector<std::byte> data =
            make_data(index % 2 == 0 ? DataKind::kRandom : DataKind::kText, size,
                      static_cast<std::uint32_t>(index * 13 + 1));
        if (table == 2) {
            // The single-symbol table only supports symbol 0.
            std::fill(data.begin(), data.end(), std::byte{0});
        }
        frames.push_back(encode_frame(data, tables[table], lanes));
        const CpuDecode cpu = cpu_decode(frames.back(), tables[table]);
        REQUIRE_EQ(cpu.status, Status::kOk);
        expected.insert(expected.end(), cpu.output.begin(), cpu.output.end());
        views.push_back(gpu_view(frames.back(), offset, table));
        offset += static_cast<std::uint32_t>(size);
    }

    std::vector<std::byte> output(expected.size());
    auto stream = Stream::create();
    REQUIRE(stream.ok());
    auto stats = digamma::cuda::rans_decode_frames(freq_all.data(), 3, lanes, views, output,
                                                   stream.value());
    REQUIRE(stats.ok());
    REQUIRE_EQ(stats.value().status, RansStatus::kOk);
    REQUIRE_EQ(stats.value().first_failed_frame, digamma::cuda::kNoFailedFrame);
    REQUIRE_EQ(stats.value().frames, static_cast<std::uint64_t>(frame_count));
    REQUIRE(output == expected);
}

TEST(cuda_rans_first_failed_frame) {
    if (!require_gpu(__func__)) {
        return;
    }
    constexpr std::uint32_t lanes = 4;
    const std::array<FrequencyTable, 2> tables{make_table(TableKind::kUniform),
                                              make_table(TableKind::kSkewed)};
    const std::vector<std::uint16_t> freq_all = concat_tables(tables);

    constexpr std::size_t frame_count = 6;
    std::vector<EncodedFrame> frames;
    frames.reserve(frame_count);
    for (std::size_t index = 0; index < frame_count; ++index) {
        const std::vector<std::byte> data =
            make_data(DataKind::kRandom, 600, static_cast<std::uint32_t>(index + 1));
        frames.push_back(encode_frame(data, tables[index % 2], lanes));
    }

    // Frame 2: one unused byte in the last region -> corrupt.
    frames[2].bytes.push_back(std::byte{0});
    header_words(frames[2]).lane_len[lanes - 1] += 1;
    // Frame 5: lane 0 has no payload -> truncated. It is the "worse" status,
    // but it comes after frame 2, so the first failure must still be frame 2.
    {
        const HeaderWords header = header_words(frames[5]);
        REQUIRE(header.lane_len[0] > 0);
        header.lane_len[1] += header.lane_len[0];
        header.lane_len[0] = 0;
    }

    std::vector<RansFrameView> views;
    views.reserve(frame_count);
    std::uint32_t offset = 0;
    for (std::size_t index = 0; index < frame_count; ++index) {
        views.push_back(gpu_view(frames[index], offset, static_cast<std::uint32_t>(index % 2)));
        offset += frames[index].raw_size;
    }

    std::vector<std::byte> output(offset);
    auto stream = Stream::create();
    REQUIRE(stream.ok());
    auto stats = digamma::cuda::rans_decode_frames(freq_all.data(), 2, lanes, views, output,
                                                   stream.value());
    REQUIRE(stats.ok());
    REQUIRE_EQ(stats.value().failed_frames, std::uint64_t{2});
    REQUIRE_EQ(stats.value().first_failed_frame, std::uint32_t{2});
    REQUIRE_EQ(stats.value().first_failed_status, RansStatus::kCorrupt);
    REQUIRE_EQ(stats.value().status, RansStatus::kCorrupt);
}

TEST(cuda_rans_low_state_slow_path) {
    if (!require_gpu(__func__)) {
        return;
    }
    // States below L are accepted by the CPU decoder (unbounded while for the
    // renormalisation). The kernel's two unrolled iterations must continue on
    // the slow path and agree with the CPU, whatever the resulting status.
    const FrequencyTable table = make_table(TableKind::kUniform);
    const std::vector<std::byte> data = make_data(DataKind::kRandom, 512, 99);
    constexpr std::uint32_t lanes = 2;
    const EncodedFrame frame = encode_frame(data, table, lanes);

    for (const std::uint32_t state : {1u, 100u, (1u << 23) / 2, (1u << 23) - 1}) {
        EncodedFrame mutated = frame;
        header_words(mutated).state[0] = state;
        const CpuDecode cpu = cpu_decode(mutated, table);
        REQUIRE(cpu.status != Status::kInvalid);  // in range, so the host accepts it

        const RansFrameView view = gpu_view(mutated, 0);
        std::vector<std::byte> output(mutated.raw_size);
        auto stream = Stream::create();
        REQUIRE(stream.ok());
        auto result = digamma::cuda::rans_decode_frames(table.freq.data(), lanes, one_view(view),
                                                        output, stream.value());
        REQUIRE(result.ok());
        REQUIRE_EQ(result.value().status, map_status(cpu.status));
        if (cpu.status == Status::kOk) {
            REQUIRE(output == cpu.output);
        }
    }
}

TEST(cuda_rans_first_failed_truncated) {
    if (!require_gpu(__func__)) {
        return;
    }
    constexpr std::uint32_t lanes = 4;
    const FrequencyTable table = make_table(TableKind::kUniform);
    constexpr std::size_t frame_count = 6;
    std::vector<EncodedFrame> frames;
    frames.reserve(frame_count);
    for (std::size_t index = 0; index < frame_count; ++index) {
        frames.push_back(encode_frame(
            make_data(DataKind::kRandom, 600, static_cast<std::uint32_t>(index + 1)), table,
            lanes));
    }

    // Frame 1 is truncated, frame 4 is corrupt: the first failure is frame 1
    // and its status is truncated even though corrupt came later.
    {
        const HeaderWords header = header_words(frames[1]);
        REQUIRE(header.lane_len[0] > 0);
        header.lane_len[1] += header.lane_len[0];
        header.lane_len[0] = 0;
    }
    frames[4].bytes.push_back(std::byte{0});
    header_words(frames[4]).lane_len[lanes - 1] += 1;

    std::vector<RansFrameView> views;
    views.reserve(frame_count);
    std::uint32_t offset = 0;
    for (const EncodedFrame& frame : frames) {
        views.push_back(gpu_view(frame, offset));
        offset += frame.raw_size;
    }

    std::vector<std::byte> output(offset);
    auto stream = Stream::create();
    REQUIRE(stream.ok());
    auto stats = digamma::cuda::rans_decode_frames(table.freq.data(), lanes, views, output,
                                                   stream.value());
    REQUIRE(stats.ok());
    REQUIRE_EQ(stats.value().failed_frames, std::uint64_t{2});
    REQUIRE_EQ(stats.value().first_failed_frame, std::uint32_t{1});
    REQUIRE_EQ(stats.value().first_failed_status, RansStatus::kTruncated);
    REQUIRE_EQ(stats.value().status, RansStatus::kTruncated);
}

TEST(cuda_rans_deterministic) {
    if (!require_gpu(__func__)) {
        return;
    }
    const FrequencyTable table = make_table(TableKind::kUniform);
    const std::vector<std::byte> data = make_data(DataKind::kRandom, 64 * 1024, 4242);
    const EncodedFrame frame = encode_frame(data, table, 8);
    const RansFrameView view = gpu_view(frame, 0);

    std::vector<std::byte> first(data.size());
    std::vector<std::byte> second(data.size());
    REQUIRE_EQ(gpu_decode(table, 8, one_view(view), first).status, RansStatus::kOk);
    REQUIRE_EQ(gpu_decode(table, 8, one_view(view), second).status, RansStatus::kOk);
    REQUIRE(first == second);
    REQUIRE(first == data);
}

TEST(cuda_rans_statuses_match_cpu) {
    if (!require_gpu(__func__)) {
        return;
    }
    const FrequencyTable table = make_table(TableKind::kUniform);
    const std::vector<std::byte> data = make_data(DataKind::kRandom, 1000, 1234);
    constexpr std::uint32_t lanes = 2;
    const EncodedFrame frame = encode_frame(data, table, lanes);

    // Lane 0 gets no payload: it must run dry while decoding -> truncated.
    {
        EncodedFrame mutated = frame;
        const HeaderWords header = header_words(mutated);
        REQUIRE(header.lane_len[0] > 0);
        header.lane_len[1] += header.lane_len[0];
        header.lane_len[0] = 0;
        check_status_matches_cpu(mutated, table, Status::kTruncated);
    }

    // One extra unused byte at the end of the last region -> final position
    // mismatch -> corrupt.
    {
        EncodedFrame mutated = frame;
        mutated.bytes.push_back(std::byte{0});
        const HeaderWords header = header_words(mutated);
        header.lane_len[lanes - 1] += 1;
        check_status_matches_cpu(mutated, table, Status::kCorrupt);
    }

    // Initial states outside [1, 2^31) are rejected on the host before the
    // kernel, matching the CPU decoder's kInvalid (no kInvalid -> kCorrupt
    // mismatch any more).
    for (const std::uint32_t invalid_state : {0u, 1u << 31}) {
        EncodedFrame mutated = frame;
        header_words(mutated).state[0] = invalid_state;
        REQUIRE_EQ(cpu_decode(mutated, table).status, Status::kInvalid);

        const RansFrameView view = gpu_view(mutated, 0);
        std::vector<std::byte> output(mutated.raw_size);
        auto stream = Stream::create();
        REQUIRE(stream.ok());
        auto result = digamma::cuda::rans_decode_frames(table.freq.data(), lanes, one_view(view),
                                                        output, stream.value());
        REQUIRE(!result.ok());
        REQUIRE_EQ(result.error(), digamma::core::ResourceError::kInvalidArgument);
    }

    // A flipped state bit that the CPU decoder reports as corrupt must give
    // the same status on the device.
    {
        bool found = false;
        for (int bit = 0; bit < 31 && !found; ++bit) {
            EncodedFrame mutated = frame;
            const HeaderWords header = header_words(mutated);
            const std::uint32_t flipped = header.state[0] ^ (1u << bit);
            if (flipped == 0 || flipped >= (1u << 31)) {
                continue;
            }
            header.state[0] = flipped;
            const CpuDecode cpu = cpu_decode(mutated, table);
            if (cpu.status == Status::kCorrupt) {
                check_status_matches_cpu(mutated, table, Status::kCorrupt);
                found = true;
            }
        }
        REQUIRE(found);
    }
}

TEST(cuda_rans_validation_errors) {
    // Argument validation happens before any CUDA call, so this test does not
    // need a GPU (a default Stream is the null stream).
    const FrequencyTable table = make_table(TableKind::kUniform);
    const std::vector<std::byte> data = make_data(DataKind::kRandom, 300, 7);
    const EncodedFrame frame = encode_frame(data, table, 4);
    const RansFrameView valid = gpu_view(frame, 0);
    std::vector<std::byte> output(frame.raw_size);
    Stream stream;

    const auto call = [&](const std::uint16_t* freq, std::uint32_t lanes,
                          std::span<const RansFrameView> views, std::span<std::byte> out) {
        return digamma::cuda::rans_decode_frames(freq, lanes, views, out, stream);
    };

    // Empty batch with an empty output is a successful no-op.
    REQUIRE(call(table.freq.data(), 4, {}, {}).ok());

    REQUIRE_EQ(call(nullptr, 4, one_view(valid), output).error(),
               digamma::core::ResourceError::kInvalidArgument);
    REQUIRE_EQ(call(table.freq.data(), 0, one_view(valid), output).error(),
               digamma::core::ResourceError::kInvalidArgument);
    REQUIRE_EQ(call(table.freq.data(), 33, one_view(valid), output).error(),
               digamma::core::ResourceError::kInvalidArgument);

    std::array<std::uint16_t, 256> bad_freq = table.freq;
    bad_freq[0] += 1;  // sum no longer 4096
    REQUIRE_EQ(call(bad_freq.data(), 4, one_view(valid), output).error(),
               digamma::core::ResourceError::kInvalidArgument);

    RansFrameView bad = valid;
    bad.raw_size = 0;
    REQUIRE_EQ(call(table.freq.data(), 4, one_view(bad), output).error(),
               digamma::core::ResourceError::kInvalidArgument);

    bad = valid;
    bad.header = valid.header.subspan(0, valid.header.size() - 1);
    REQUIRE_EQ(call(table.freq.data(), 4, one_view(bad), output).error(),
               digamma::core::ResourceError::kInvalidArgument);

    // Header and descriptor disagree: the CPU decoder reports that frame as
    // corrupt, so the call succeeds and the frame status carries it.
    bad = valid;
    bad.raw_size += 1;
    std::vector<std::byte> bigger(bad.raw_size);
    const auto mismatched = call(table.freq.data(), 4, one_view(bad), bigger);
    REQUIRE(mismatched.ok());
    REQUIRE_EQ(mismatched.value().status, RansStatus::kCorrupt);
    REQUIRE_EQ(mismatched.value().first_failed_frame, std::uint32_t{0});

    bad = valid;
    bad.payload = valid.payload.subspan(0, valid.payload.size() - 1);  // lane_len sum mismatch
    REQUIRE_EQ(call(table.freq.data(), 4, one_view(bad), output).error(),
               digamma::core::ResourceError::kInvalidArgument);

    bad = valid;
    bad.out_offset = 1;  // out_offset + raw_size > output.size()
    REQUIRE_EQ(call(table.freq.data(), 4, one_view(bad), output).error(),
               digamma::core::ResourceError::kInvalidArgument);

    // Two frames covering twice the output but overlapping at offset 0.
    const std::array<RansFrameView, 2> overlapping{valid, valid};
    std::vector<std::byte> doubled(2 * frame.raw_size);
    REQUIRE_EQ(call(table.freq.data(), 4, overlapping, doubled).error(),
               digamma::core::ResourceError::kInvalidArgument);
}

TEST(cuda_rans_throughput) {
    if (!require_gpu(__func__)) {
        return;
    }
    const FrequencyTable table = make_table(TableKind::kUniform);
    constexpr std::uint32_t lanes = 8;
    constexpr std::size_t size = 64 * 1024;
    constexpr int iterations = 20;

    const std::vector<std::byte> data = make_data(DataKind::kRandom, size, 99);
    const EncodedFrame frame = encode_frame(data, table, lanes);
    const RansFrameView view = gpu_view(frame, 0);
    std::vector<std::byte> output(size);

    auto stream = Stream::create();
    REQUIRE(stream.ok());
    const auto run = [&]() {
        auto stats = digamma::cuda::rans_decode_frames(table.freq.data(), lanes, one_view(view),
                                                      output, stream.value());
        REQUIRE(stats.ok());
        REQUIRE_EQ(stats.value().status, RansStatus::kOk);
    };
    run();  // warm-up

    const auto start = std::chrono::steady_clock::now();
    for (int iteration = 0; iteration < iterations; ++iteration) {
        run();
    }
    const auto stop = std::chrono::steady_clock::now();
    const double seconds =
        std::chrono::duration<double>(stop - start).count();
    const double bytes = static_cast<double>(size) * iterations;
    std::printf("[ INFO ] rANS GPU decode (64 KiB frame, lanes=8): %.0f symbols/s, %.1f MiB/s\n",
                bytes / seconds, bytes / seconds / (1024.0 * 1024.0));
}

TEST(cuda_rans_additional_device_bytes_is_per_slot) {
    // No GPU needed: the check is pure arithmetic over the staging sizes.
    using digamma::cuda::additional_device_bytes;
    using digamma::cuda::RansDeviceStaging;

    RansDeviceStaging cached;
    cached.header_bytes = 4096;
    cached.payload_bytes = 16;
    cached.status_bytes = 8;

    // The same call on the warmed workspace allocates nothing.
    REQUIRE_EQ(additional_device_bytes(cached, cached), std::uint64_t{0});

    // The payload slot grows while the total stays below the cached total: a
    // total-based check would report 0 and let the call allocate over budget.
    RansDeviceStaging needed = cached;
    needed.header_bytes = 0;
    needed.payload_bytes = cached.payload_bytes + 100;
    REQUIRE(needed.payload_bytes + needed.header_bytes + needed.status_bytes <
            cached.header_bytes + cached.payload_bytes + cached.status_bytes);
    REQUIRE_EQ(additional_device_bytes(cached, needed), std::uint64_t{100});

    // Slots that shrink contribute nothing; only growth counts.
    RansDeviceStaging smaller;
    smaller.frequency_bytes = 1;
    REQUIRE_EQ(additional_device_bytes(cached, smaller), std::uint64_t{1});
}
