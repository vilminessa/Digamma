// GPU rANS decode checked bit-for-bit against the CPU decoder.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <random>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "cuda_test_util.hpp"
#include "digamma/codec/rans/codec.hpp"
#include "digamma/codec/rans/common.hpp"
#include "digamma/codec/rans/model.hpp"
#include "digamma/codec/rans/serialize.hpp"
#include "digamma/cuda/buffer.hpp"
#include "digamma/cuda/rans.hpp"
#include "test.hpp"

namespace {

using digamma::codec::rans::DecodeTable;
using digamma::codec::rans::EncoderOutput;
using digamma::codec::rans::FrameView;
using digamma::codec::rans::FrequencyTable;
using digamma::codec::rans::Status;
using digamma::cuda::RansDecodeStats;
using digamma::cuda::RansFrameView;
using digamma::cuda::RansStatus;
using digamma::cuda::Stream;

bool require_gpu(const char* name) {
    return digamma::cuda::test::require_device(name);
}

std::span<const RansFrameView> one_view(const RansFrameView& view) {
    return std::span<const RansFrameView>(&view, 1);
}

enum class TableKind { kUniform, kSingle, kSkewed };
enum class DataKind { kRandom, kText, kZeros, kMixed };

FrequencyTable make_table(TableKind kind) {
    FrequencyTable table;
    switch (kind) {
        case TableKind::kUniform:
            table.freq.fill(16);  // 256 * 16 = 4096
            break;
        case TableKind::kSingle:
            table.freq.fill(0);
            table.freq[0] = 4096;  // a degenerate table: one symbol owns the scale
            break;
        case TableKind::kSkewed: {
            table.freq.fill(1);  // every symbol stays decodable
            std::uint32_t extra = 4096 - 256;
            const std::array<std::pair<int, int>, 7> bumps{
                {{'e', 1000}, {' ', 800}, {'a', 600}, {0, 500}, {255, 400}, {127, 300}, {42, 240}}};
            for (const auto& [symbol, value] : bumps) {
                table.freq[static_cast<std::size_t>(symbol)] += static_cast<std::uint16_t>(value);
                extra -= static_cast<std::uint32_t>(value);
            }
            table.freq[7] += static_cast<std::uint16_t>(extra);
            break;
        }
    }
    digamma::codec::rans::build_cum(table.freq, table.cum);
    return table;
}

std::vector<std::byte> make_data(DataKind kind, std::size_t size, std::uint32_t seed) {
    constexpr std::string_view kText = "the quick brown fox jumps over the lazy dog 0123456789 ";
    std::mt19937 rng(seed);
    std::vector<std::byte> data(size);
    for (std::size_t index = 0; index < size; ++index) {
        std::uint8_t value = 0;
        switch (kind) {
            case DataKind::kRandom:
                value = static_cast<std::uint8_t>(rng() & 0xFFu);
                break;
            case DataKind::kText:
                value = static_cast<std::uint8_t>(kText[rng() % kText.size()]);
                break;
            case DataKind::kZeros:
                value = 0;
                break;
            case DataKind::kMixed:
                switch ((index / 64) % 3) {
                    case 0:
                        value = static_cast<std::uint8_t>(rng() & 0xFFu);
                        break;
                    case 1:
                        value = 0;
                        break;
                    default:
                        value = static_cast<std::uint8_t>(kText[rng() % kText.size()]);
                        break;
                }
                break;
        }
        data[index] = static_cast<std::byte>(value);
    }
    return data;
}

struct EncodedFrame {
    std::vector<std::byte> bytes;
    std::uint32_t lanes = 0;
    std::uint32_t raw_size = 0;
};

// The header is raw_size u32 | state[N] u32 | lane_len[N] u32.
struct HeaderWords {
    std::uint32_t* raw_size = nullptr;
    std::uint32_t* state = nullptr;
    std::uint32_t* lane_len = nullptr;
};

HeaderWords header_words(EncodedFrame& frame) {
    auto* words = reinterpret_cast<std::uint32_t*>(frame.bytes.data());
    return {words, words + 1, words + 1 + frame.lanes};
}

EncodedFrame encode_frame(std::span<const std::byte> data, const FrequencyTable& table,
                          std::uint32_t lanes) {
    EncoderOutput encoded;
    REQUIRE_EQ(digamma::codec::rans::encode(data, table, digamma::codec::rans::kDefaultParams,
                                            lanes, encoded),
               Status::kOk);
    EncodedFrame frame;
    frame.lanes = lanes;
    frame.raw_size = static_cast<std::uint32_t>(data.size());
    REQUIRE_EQ(digamma::codec::rans::write_frame(encoded, frame.raw_size, frame.bytes),
               Status::kOk);
    return frame;
}

FrameView parse_frame(const EncodedFrame& frame) {
    FrameView view;
    std::size_t consumed = 0;
    REQUIRE_EQ(digamma::codec::rans::read_frame(frame.bytes, frame.lanes, view, consumed),
               Status::kOk);
    REQUIRE_EQ(consumed, frame.bytes.size());
    return view;
}

RansFrameView gpu_view(const EncodedFrame& frame, std::uint32_t out_offset) {
    const FrameView parsed = parse_frame(frame);
    RansFrameView view;
    view.header = std::span<const std::byte>(frame.bytes.data(), 4 + 8 * frame.lanes);
    view.payload = parsed.payload;
    view.raw_size = frame.raw_size;
    view.out_offset = out_offset;
    return view;
}

struct CpuDecode {
    Status status = Status::kInvalid;
    std::vector<std::byte> output;
};

CpuDecode cpu_decode(const EncodedFrame& frame, const FrequencyTable& table) {
    const FrameView parsed = parse_frame(frame);
    DecodeTable lut;
    REQUIRE_EQ(digamma::codec::rans::build_lut(table, digamma::codec::rans::kScale, lut),
               Status::kOk);
    CpuDecode result;
    result.status = digamma::codec::rans::decode(
        parsed.state, parsed.lane_len, parsed.payload, parsed.raw_size, lut,
        digamma::codec::rans::kDefaultParams, frame.lanes, result.output);
    return result;
}

RansStatus map_status(Status status) {
    switch (status) {
        case Status::kOk:
            return RansStatus::kOk;
        case Status::kTruncated:
            return RansStatus::kTruncated;
        case Status::kCorrupt:
        case Status::kInvalid:  // the device has no separate invalid code
            return RansStatus::kCorrupt;
    }
    return RansStatus::kCorrupt;
}

RansDecodeStats gpu_decode(const FrequencyTable& table, std::uint32_t lanes,
                           std::span<const RansFrameView> views, std::span<std::byte> output) {
    auto stream = Stream::create();
    REQUIRE(stream.ok());
    auto stats =
        digamma::cuda::rans_decode_frames(table.freq.data(), lanes, views, output, stream.value());
    REQUIRE(stats.ok());
    return std::move(stats).value();
}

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

    // A zero initial state is rejected by the CPU decoder as invalid and is
    // reported as corrupt on the device.
    {
        EncodedFrame mutated = frame;
        const HeaderWords header = header_words(mutated);
        header.state[0] = 0;
        check_status_matches_cpu(mutated, table, Status::kInvalid);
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

    bad = valid;
    bad.raw_size += 1;  // header and descriptor disagree
    REQUIRE_EQ(call(table.freq.data(), 4, one_view(bad), output).error(),
               digamma::core::ResourceError::kInvalidArgument);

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
