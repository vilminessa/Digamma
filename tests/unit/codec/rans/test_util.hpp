#pragma once

// Helpers shared by the rANS unit tests.

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string_view>
#include <utility>
#include <vector>

#include "digamma/codec/rans/codec.hpp"
#include "digamma/codec/detail/rans/model.hpp"
#include "digamma/codec/detail/rans/serialize.hpp"
#include "test.hpp"

namespace rans_test {

using digamma::codec::rans::DecodeTable;
using digamma::codec::rans::Descriptor;
using digamma::codec::rans::EncoderOutput;
using digamma::codec::rans::FrequencyTable;
using digamma::codec::rans::CoderParams;
using digamma::codec::rans::Status;

inline std::vector<std::byte> bytes_of(std::string_view text) {
    std::vector<std::byte> out(text.size());
    for (std::size_t index = 0; index < text.size(); ++index) {
        out[index] = static_cast<std::byte>(static_cast<unsigned char>(text[index]));
    }
    return out;
}

inline FrequencyTable table_of(std::initializer_list<std::pair<int, int>> entries) {
    FrequencyTable table;
    for (const auto& [symbol, value] : entries) {
        table.freq[static_cast<std::size_t>(symbol)] = static_cast<std::uint16_t>(value);
    }
    digamma::codec::rans::build_cum(table.freq, table.cum);
    return table;
}

// A table with all 256 symbols equally likely (freq = scale / 256).
inline FrequencyTable uniform_table(std::uint32_t scale = digamma::codec::rans::kScale) {
    FrequencyTable table;
    const std::uint16_t per_symbol = static_cast<std::uint16_t>(scale / 256);
    table.freq.fill(per_symbol);
    digamma::codec::rans::build_cum(table.freq, table.cum);
    return table;
}

inline CoderParams params_of(std::uint32_t scale_bits, std::uint32_t lower_bound) {
    return CoderParams{scale_bits, std::uint32_t{1} << scale_bits, lower_bound};
}

inline DecodeTable lut_of(const FrequencyTable& table, std::uint32_t scale) {
    DecodeTable lut;
    REQUIRE_EQ(digamma::codec::rans::build_lut(table, scale, lut), Status::kOk);
    return lut;
}

inline std::vector<std::uint32_t> lane_lengths(const EncoderOutput& encoded) {
    std::vector<std::uint32_t> lengths;
    lengths.reserve(encoded.regions.size());
    for (const std::vector<std::byte>& region : encoded.regions) {
        lengths.push_back(static_cast<std::uint32_t>(region.size()));
    }
    return lengths;
}

inline std::vector<std::byte> concat_regions(const EncoderOutput& encoded) {
    std::vector<std::byte> payload;
    for (const std::vector<std::byte>& region : encoded.regions) {
        payload.insert(payload.end(), region.begin(), region.end());
    }
    return payload;
}

inline std::vector<std::byte> decode_all(const std::vector<std::uint32_t>& state,
                                        const std::vector<std::uint32_t>& lane_len,
                                        const std::vector<std::byte>& payload,
                                        std::uint32_t raw_size,
                                        std::size_t max_output,
                                        const DecodeTable& lut,
                                        const CoderParams& params) {
    std::vector<std::byte> out;
    const std::uint32_t lanes = static_cast<std::uint32_t>(state.size());
    const Status status = digamma::codec::rans::decode(state, lane_len, payload, raw_size,
                                                      max_output, lut, params, lanes, out);
    REQUIRE_EQ(status, Status::kOk);
    return out;
}

}  // namespace rans_test
