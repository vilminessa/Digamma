#pragma once

// Helpers shared by the CUDA rANS tests: CPU reference frames, frequency
// tables, generated data and the GPU decode wrappers.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <random>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "cuda_test_util.hpp"
#include "digamma/codec/rans/codec.hpp"
#include "digamma/codec/rans/common.hpp"
#include "digamma/codec/detail/rans/model.hpp"
#include "digamma/codec/detail/rans/serialize.hpp"
#include "digamma/cuda/buffer.hpp"
#include "digamma/cuda/rans.hpp"
#include "test.hpp"

namespace rans_test {

using digamma::codec::rans::DecodeTable;
using digamma::codec::rans::EncoderOutput;
using digamma::codec::rans::FrameView;
using digamma::codec::rans::FrequencyTable;
using digamma::codec::rans::Status;
using digamma::cuda::RansDecodeStats;
using digamma::cuda::RansFrameView;
using digamma::cuda::RansStatus;
using digamma::cuda::Stream;

inline bool require_gpu(const char* name) {
    return digamma::cuda::test::require_device(name);
}

inline std::span<const RansFrameView> one_view(const RansFrameView& view) {
    return std::span<const RansFrameView>(&view, 1);
}

enum class TableKind { kUniform, kSingle, kSkewed };
enum class DataKind { kRandom, kText, kZeros, kMixed };

inline FrequencyTable make_table(TableKind kind) {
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

inline std::vector<std::byte> make_data(DataKind kind, std::size_t size, std::uint32_t seed) {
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

inline HeaderWords header_words(EncodedFrame& frame) {
    auto* words = reinterpret_cast<std::uint32_t*>(frame.bytes.data());
    return {words, words + 1, words + 1 + frame.lanes};
}

inline EncodedFrame encode_frame(std::span<const std::byte> data, const FrequencyTable& table,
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

inline FrameView parse_frame(const EncodedFrame& frame) {
    FrameView view;
    std::size_t consumed = 0;
    REQUIRE_EQ(digamma::codec::rans::read_frame(frame.bytes, frame.lanes, view, consumed),
               Status::kOk);
    REQUIRE_EQ(consumed, frame.bytes.size());
    return view;
}

inline RansFrameView gpu_view(const EncodedFrame& frame, std::uint32_t out_offset,
                              std::uint32_t table_index = 0) {
    const FrameView parsed = parse_frame(frame);
    RansFrameView view;
    view.header = std::span<const std::byte>(frame.bytes.data(), 4 + 8 * frame.lanes);
    view.payload = parsed.payload;
    view.raw_size = frame.raw_size;
    view.out_offset = out_offset;
    view.table_index = table_index;
    return view;
}

// Packs several frequency tables into the layout the multi-table calls expect.
inline std::vector<std::uint16_t> concat_tables(std::span<const FrequencyTable> tables) {
    std::vector<std::uint16_t> freq(tables.size() * 256);
    for (std::size_t table = 0; table < tables.size(); ++table) {
        std::copy(tables[table].freq.begin(), tables[table].freq.end(),
                  freq.begin() + static_cast<std::ptrdiff_t>(table * 256));
    }
    return freq;
}

struct CpuDecode {
    Status status = Status::kInvalid;
    std::vector<std::byte> output;
};

inline CpuDecode cpu_decode(const EncodedFrame& frame, const FrequencyTable& table) {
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

inline RansStatus map_status(Status status) {
    switch (status) {
        case Status::kOk:
            return RansStatus::kOk;
        case Status::kTruncated:
            return RansStatus::kTruncated;
        case Status::kCorrupt:
        case Status::kInvalid:  // the device has no separate invalid code
        case Status::kUnsupported:  // nor unsupported / OOM codes: treat them
        case Status::kOutOfMemory:  // as a generic data failure
            return RansStatus::kCorrupt;
    }
    return RansStatus::kCorrupt;
}

inline RansDecodeStats gpu_decode(const FrequencyTable& table, std::uint32_t lanes,
                                  std::span<const RansFrameView> views,
                                  std::span<std::byte> output) {
    auto stream = Stream::create();
    REQUIRE(stream.ok());
    auto stats =
        digamma::cuda::rans_decode_frames(table.freq.data(), lanes, views, output, stream.value());
    REQUIRE(stats.ok());
    return std::move(stats).value();
}

}  // namespace rans_test
