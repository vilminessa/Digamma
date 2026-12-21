// Fuzz target: the rANS frame parser and decoder.
//
// The input is read as an optional 522-byte descriptor (lanes + frequency
// table) followed by a substream frame. When the descriptor does not parse,
// the harness derives a table by normalising the input's own byte histogram
// and takes the lane count from the first byte, so arbitrary input still
// reaches read_frame()/decode() with a usable model.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/rans/codec.hpp"
#include "digamma/codec/rans/common.hpp"
#include "digamma/codec/detail/rans/model.hpp"
#include "digamma/codec/detail/rans/serialize.hpp"
#include "fuzz_entry.hpp"

namespace {

// Output budget: decode() rejects a raw_size above it before allocating.
constexpr std::size_t kMaxOutput = 16u << 20;  // 16 MiB

using digamma::codec::rans::FrequencyTable;

// One frequency per observed symbol, normalised to the rANS scale.
FrequencyTable table_from_bytes(std::span<const std::byte> data) {
    using namespace digamma::codec::rans;
    std::array<std::uint64_t, kSymbols> histogram{};
    for (const std::byte value : data) {
        ++histogram[std::to_integer<std::size_t>(value)];
    }
    FrequencyTable table;
    if (data.empty() || normalize(histogram, data.size(), kScale, table.freq) != Status::kOk) {
        return table;
    }
    build_cum(table.freq, table.cum);
    return table;
}

}  // namespace

extern "C" int FUZZ_ENTRY(const std::uint8_t* data, std::size_t size) {
    using namespace digamma::codec::rans;
    if (size == 0) {
        return 0;
    }
    const std::span<const std::byte> bytes(reinterpret_cast<const std::byte*>(data), size);

    FrequencyTable table;
    std::uint32_t lanes = 0;
    std::size_t cursor = 0;
    Descriptor descriptor;
    if (read_descriptor(bytes, descriptor, cursor) == Status::kOk) {
        table = descriptor.table;
        lanes = descriptor.lanes;
    } else {
        table = table_from_bytes(bytes);
        lanes = 1 + std::to_integer<std::uint32_t>(bytes[0]) % kMaxLanes;
        cursor = 1;
    }
    if (total(table.freq) != kScale) {
        return 0;
    }

    DecodeTable lut;
    if (build_lut(table, kScale, lut) != Status::kOk) {
        return 0;
    }

    FrameView frame;
    std::size_t consumed = 0;
    if (read_frame(bytes.subspan(cursor), lanes, frame, consumed) != Status::kOk) {
        return 0;
    }

    std::vector<std::byte> out;
    (void)decode(frame.state, frame.lane_len, frame.payload, frame.raw_size, kMaxOutput, lut, kDefaultParams,
                 lanes, out);
    return 0;
}
