// Round-trip property tests: encode -> serialize -> parse -> decode.

#include <array>
#include <cstddef>
#include <cstdint>
#include <random>
#include <span>
#include <string_view>
#include <vector>

#include "test_util.hpp"

using digamma::codec::rans::build_cum;
using digamma::codec::rans::build_lut;
using digamma::codec::rans::decode;
using digamma::codec::rans::Descriptor;
using digamma::codec::rans::encode;
using digamma::codec::rans::FrameView;
using digamma::codec::rans::kDefaultParams;
using digamma::codec::rans::kScale;
using digamma::codec::rans::kSymbols;
using digamma::codec::rans::normalize;
using digamma::codec::rans::read_descriptor;
using digamma::codec::rans::read_frame;
using digamma::codec::rans::Status;
using digamma::codec::rans::write_descriptor;
using digamma::codec::rans::write_frame;

namespace {

enum class Distribution { kUniform, kText, kSingle, kAllSymbols };

constexpr std::array<Distribution, 4> kDistributions{
    Distribution::kUniform,
    Distribution::kText,
    Distribution::kSingle,
    Distribution::kAllSymbols,
};

constexpr std::string_view kText =
    "the quick brown fox jumps over the lazy dog 0123456789 the quick brown fox";

std::vector<std::byte> make_data(Distribution distribution, std::size_t size, std::mt19937& rng) {
    std::vector<std::byte> data(size);
    for (std::size_t index = 0; index < size; ++index) {
        std::uint8_t value = 0;
        switch (distribution) {
            case Distribution::kUniform:
                value = static_cast<std::uint8_t>(rng() & 0xFFu);
                break;
            case Distribution::kText:
                value = static_cast<std::uint8_t>(kText[rng() % kText.size()]);
                break;
            case Distribution::kSingle:
                value = static_cast<std::uint8_t>('a');
                break;
            case Distribution::kAllSymbols:
                value = static_cast<std::uint8_t>(index % kSymbols);
                break;
        }
        data[index] = static_cast<std::byte>(value);
    }
    return data;
}

std::array<std::uint64_t, kSymbols> histogram_of(std::span<const std::byte> data) {
    std::array<std::uint64_t, kSymbols> histogram{};
    for (const std::byte value : data) {
        ++histogram[std::to_integer<std::size_t>(value)];
    }
    return histogram;
}

void roundtrip(Distribution distribution, std::size_t size, std::uint32_t lanes) {
    const unsigned seed = static_cast<unsigned>(size * 1315423911u + lanes * 2654435761u +
                                                static_cast<unsigned>(distribution) * 97u);
    std::mt19937 rng(seed);
    const std::vector<std::byte> data = make_data(distribution, size, rng);

    std::array<std::uint16_t, kSymbols> freq{};
    REQUIRE_EQ(normalize(histogram_of(data), static_cast<std::uint64_t>(data.size()), kScale, freq),
               Status::kOk);
    digamma::codec::rans::FrequencyTable table;
    table.freq = freq;
    build_cum(freq, table.cum);

    const Descriptor descriptor{static_cast<std::uint8_t>(lanes), table};
    std::vector<std::byte> descriptor_bytes;
    REQUIRE_EQ(write_descriptor(descriptor, descriptor_bytes), Status::kOk);

    Descriptor parsed;
    std::size_t consumed = 0;
    REQUIRE_EQ(read_descriptor(descriptor_bytes, parsed, consumed), Status::kOk);
    REQUIRE_EQ(consumed, descriptor_bytes.size());
    REQUIRE_EQ(parsed.lanes, descriptor.lanes);
    REQUIRE(parsed.table.freq == table.freq);
    REQUIRE(parsed.table.cum == table.cum);

    digamma::codec::rans::DecodeTable lut;
    REQUIRE_EQ(build_lut(parsed.table, kScale, lut), Status::kOk);

    digamma::codec::rans::EncoderOutput encoded;
    REQUIRE_EQ(encode(data, table, kDefaultParams, lanes, encoded), Status::kOk);

    std::vector<std::byte> frame_bytes;
    REQUIRE_EQ(write_frame(encoded, static_cast<std::uint32_t>(data.size()), frame_bytes),
               Status::kOk);

    FrameView frame;
    REQUIRE_EQ(read_frame(frame_bytes, lanes, frame, consumed), Status::kOk);
    REQUIRE_EQ(consumed, frame_bytes.size());
    REQUIRE_EQ(frame.raw_size, static_cast<std::uint32_t>(data.size()));

    std::vector<std::byte> decoded;
    REQUIRE_EQ(decode(frame.state, frame.lane_len, frame.payload, frame.raw_size, data.size(),
                      lut, kDefaultParams, lanes, decoded),
               Status::kOk);
    REQUIRE_EQ(decoded.size(), data.size());
    REQUIRE(decoded == data);
}

}  // namespace

TEST(rans_roundtrip_small_sizes) {
    for (const std::size_t size : {std::size_t{1}, std::size_t{100}}) {
        for (const Distribution distribution : kDistributions) {
            for (const std::uint32_t lanes : {1u, 2u, 8u, 32u}) {
                roundtrip(distribution, size, lanes);
            }
        }
    }
}

TEST(rans_roundtrip_megabyte) {
    for (const Distribution distribution : kDistributions) {
        for (const std::uint32_t lanes : {1u, 2u, 8u, 32u}) {
            roundtrip(distribution, std::size_t{1'000'000}, lanes);
        }
    }
}
