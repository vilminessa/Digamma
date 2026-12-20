#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <vector>

#include "digamma/util/varint.hpp"
#include "test.hpp"

using digamma::util::decode_varint;
using digamma::util::decode_varint_canonical;
using digamma::util::encode_varint;
using digamma::util::kMaxVarintBytes;
using digamma::util::varint_size;
using digamma::util::VarintDecode;
using digamma::util::VarintError;
using digamma::util::zigzag_decode;
using digamma::util::zigzag_encode;

namespace {

std::vector<std::byte> to_bytes(std::initializer_list<uint8_t> values) {
    std::vector<std::byte> result;
    result.reserve(values.size());
    for (const uint8_t value : values) {
        result.push_back(static_cast<std::byte>(value));
    }
    return result;
}

std::vector<std::byte> encode(uint64_t value) {
    std::array<std::byte, kMaxVarintBytes> buffer{};
    const std::size_t size = encode_varint(value, buffer);
    REQUIRE(size > 0);
    return std::vector<std::byte>(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(size));
}

}  // namespace

TEST(varint_round_trip) {
    constexpr uint64_t kValues[] = {0, 1, 127, 128, 300, 16384, std::numeric_limits<uint64_t>::max()};
    for (const uint64_t value : kValues) {
        const std::vector<std::byte> encoded = encode(value);
        REQUIRE_EQ(encoded.size(), varint_size(value));

        const std::optional<digamma::util::DecodedVarint> decoded = decode_varint(encoded);
        REQUIRE(decoded.has_value());
        REQUIRE_EQ(decoded->value, value);
        REQUIRE_EQ(decoded->size, encoded.size());
    }
}

TEST(varint_known_encodings) {
    const std::vector<std::byte> one = encode(1);
    const std::vector<std::byte> max = encode(std::numeric_limits<uint64_t>::max());
    REQUIRE_EQ(one, to_bytes({0x01}));
    REQUIRE_EQ(encode(127), to_bytes({0x7F}));
    REQUIRE_EQ(encode(128), to_bytes({0x80, 0x01}));
    REQUIRE_EQ(encode(300), to_bytes({0xAC, 0x02}));
    REQUIRE_EQ(encode(16384), to_bytes({0x80, 0x80, 0x01}));
    REQUIRE_EQ(max, to_bytes({0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01}));
}

TEST(varint_truncated_input) {
    const std::vector<std::byte> encoded = encode(300);  // two bytes
    REQUIRE(encoded.size() == 2);

    const std::vector<std::byte> first_byte(encoded.begin(), encoded.begin() + 1);
    REQUIRE(!decode_varint(first_byte).has_value());
    REQUIRE(!decode_varint(std::vector<std::byte>{}).has_value());

    // The offset form must not advance on failure.
    const std::vector<std::byte> data = to_bytes({0x00, 0xAC});
    std::size_t offset = 1;
    REQUIRE(!decode_varint(data, offset).has_value());
    REQUIRE_EQ(offset, std::size_t{1});
}

TEST(varint_overflow) {
    // Unterminated: ten continuation bytes.
    REQUIRE(!decode_varint(to_bytes({0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80})).has_value());
    // The 10th byte carries a bit above 63.
    REQUIRE(!decode_varint(to_bytes({0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x02})).has_value());
    // Ten bytes where the last one sets bit 63 are fine.
    const std::optional<digamma::util::DecodedVarint> max =
        decode_varint(to_bytes({0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01}));
    REQUIRE(max.has_value());
    REQUIRE_EQ(max->value, std::numeric_limits<uint64_t>::max());
}

TEST(varint_offset_decoding) {
    std::vector<std::byte> data = to_bytes({0xAA});
    const std::vector<std::byte> encoded = encode(16384);
    data.insert(data.end(), encoded.begin(), encoded.end());
    data.push_back(std::byte{0xBB});

    std::size_t offset = 1;
    const std::optional<uint64_t> value = decode_varint(data, offset);
    REQUIRE(value.has_value());
    REQUIRE_EQ(*value, uint64_t{16384});
    REQUIRE_EQ(offset, std::size_t{4});
}

TEST(varint_encode_too_small) {
    std::array<std::byte, 1> buffer{};
    REQUIRE_EQ(encode_varint(300, buffer), std::size_t{0});
    REQUIRE_EQ(encode_varint(127, buffer), std::size_t{1});
}

TEST(varint_canonical_rejects_non_canonical) {
    // Redundant trailing zero groups: the same value has a shorter encoding.
    for (const std::vector<std::byte>& data :
         {to_bytes({0x80, 0x00}), to_bytes({0x81, 0x00}), to_bytes({0xFF, 0x00})}) {
        std::size_t offset = 0;
        const VarintDecode decoded = decode_varint_canonical(data, offset);
        REQUIRE_EQ(decoded.error, VarintError::kNonCanonical);
        REQUIRE_EQ(offset, std::size_t{0});  // offset is left untouched
    }
    // The legacy wrapper inherits the canonical rule.
    REQUIRE(!decode_varint(to_bytes({0x80, 0x00})).has_value());
}

TEST(varint_canonical_rejects_truncated) {
    std::size_t offset = 0;
    REQUIRE_EQ(decode_varint_canonical(to_bytes({}), offset).error, VarintError::kTruncated);
    REQUIRE_EQ(decode_varint_canonical(to_bytes({0x80}), offset).error, VarintError::kTruncated);

    offset = 5;  // offset past the end
    REQUIRE_EQ(decode_varint_canonical(to_bytes({0x01}), offset).error, VarintError::kTruncated);
    REQUIRE_EQ(offset, std::size_t{5});
}

TEST(varint_canonical_rejects_too_long) {
    // Ten continuation bytes would need an eleventh byte.
    const std::vector<std::byte> data =
        to_bytes({0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80});
    std::size_t offset = 0;
    REQUIRE_EQ(decode_varint_canonical(data, offset).error, VarintError::kTooLong);
    REQUIRE_EQ(offset, std::size_t{0});
}

TEST(varint_canonical_rejects_overflow) {
    // The tenth byte carries a bit above bit 63.
    const std::vector<std::byte> data =
        to_bytes({0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x02});
    std::size_t offset = 0;
    REQUIRE_EQ(decode_varint_canonical(data, offset).error, VarintError::kOverflow);
}

TEST(varint_canonical_accepts_max) {
    const std::vector<std::byte> data =
        to_bytes({0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01});
    std::size_t offset = 0;
    const VarintDecode decoded = decode_varint_canonical(data, offset);
    REQUIRE(decoded.ok());
    REQUIRE_EQ(decoded.value, std::numeric_limits<uint64_t>::max());
    REQUIRE_EQ(decoded.size, std::size_t{10});
    REQUIRE_EQ(offset, data.size());
}

TEST(zigzag_known_values) {
    REQUIRE_EQ(zigzag_encode(0), uint64_t{0});
    REQUIRE_EQ(zigzag_encode(-1), uint64_t{1});
    REQUIRE_EQ(zigzag_encode(1), uint64_t{2});
    REQUIRE_EQ(zigzag_encode(-2), uint64_t{3});
    REQUIRE_EQ(zigzag_encode(std::numeric_limits<int64_t>::max()), uint64_t{0xFFFFFFFFFFFFFFFE});
    REQUIRE_EQ(zigzag_encode(std::numeric_limits<int64_t>::min()), uint64_t{0xFFFFFFFFFFFFFFFF});
}

TEST(zigzag_round_trip) {
    constexpr int64_t kValues[] = {-1, 0, 1, std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max()};
    for (const int64_t value : kValues) {
        REQUIRE_EQ(zigzag_decode(zigzag_encode(value)), value);
    }
}
