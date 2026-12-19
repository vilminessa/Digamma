#include "digamma/codec/lz/encoder.hpp"

#include <stdexcept>

#include "digamma/codec/lz/parser.hpp"

namespace digamma::codec::lz {
namespace {

void append_distance(LzStreams& streams, StreamIndex index, uint32_t segment, uint8_t value) {
    streams.stream(index).push_back(static_cast<std::byte>(value));
    streams.segments(index)[segment] += 1;
}

void check_size(std::size_t size) {
    if (size > 0xFFFFFFFFull) {
        throw std::length_error("LZ block does not fit the 32-bit uncompressed_size field");
    }
}

}  // namespace

Config fast_config() {
    Config config;
    config.match_finder = kFastParams;
    return config;
}

Config max_config() {
    Config config;
    config.match_finder = kMaxParams;
    return config;
}

LzHeader make_header(std::size_t uncompressed_size, const Config& config) {
    check_size(uncompressed_size);
    LzHeader header;
    header.version = kLzVersion;
    header.window_block = config.window_block;
    header.table_per_segment = config.table_per_segment;
    header.uncompressed_size = static_cast<uint32_t>(uncompressed_size);
    header.segment_shift = config.segment_shift;
    header.stream_mask = kAllStreamsMask;
    header.num_segments = num_segments(header.uncompressed_size, config.segment_shift);
    return header;
}

LzStreams encode(std::span<const std::byte> data, const Config& config) {
    check_size(data.size());
    const std::vector<Token> tokens = parse(data, config.match_finder, config.max_window);

    LzStreams streams;
    streams.resize_segments(num_segments(static_cast<uint32_t>(data.size()), config.segment_shift));

    for (const Token& token : tokens) {
        const uint32_t segment = segment_of(token.position, config.segment_shift);
        if (token.kind == Token::Kind::kLiteralRun) {
            std::vector<std::byte>& literals = streams.stream(StreamIndex::kLit);
            for (uint32_t offset = 0; offset < token.length; ++offset) {
                literals.push_back(data[token.position + offset]);
            }
            streams.segments(StreamIndex::kLit)[segment] += token.length;
            append_lz_value(streams.stream(StreamIndex::kLl), token.length);
            streams.segments(StreamIndex::kLl)[segment] += static_cast<uint32_t>(lz_value_size(token.length));
        } else {
            const uint32_t matchlen_code = token.length - kMinMatch;
            append_lz_value(streams.stream(StreamIndex::kMl), matchlen_code);
            streams.segments(StreamIndex::kMl)[segment] += static_cast<uint32_t>(lz_value_size(matchlen_code));
            const uint32_t dcode = token.distance - 1;
            append_distance(streams, StreamIndex::kD0, segment, static_cast<uint8_t>(dcode & 0xFFu));
            append_distance(streams, StreamIndex::kD1, segment, static_cast<uint8_t>((dcode >> 8) & 0xFFu));
            append_distance(streams, StreamIndex::kD2, segment, static_cast<uint8_t>((dcode >> 16) & 0xFFu));
        }
    }
    return streams;
}

}  // namespace digamma::codec::lz
