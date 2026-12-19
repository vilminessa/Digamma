#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "digamma/util/byte_io.hpp"
#include "test.hpp"

using digamma::util::ByteReader;
using digamma::util::ByteWriter;
using digamma::util::load_u16_le;
using digamma::util::load_u32_le;
using digamma::util::load_u64_le;
using digamma::util::store_u16_le;
using digamma::util::store_u32_le;
using digamma::util::store_u64_le;

namespace {

template <typename T>
T require_value(const std::optional<T>& value) {
    REQUIRE(value.has_value());
    return *value;
}

}  // namespace

TEST(byte_io_little_endian_layout) {
    std::array<std::byte, 8> buffer{};
    store_u16_le(buffer.data(), 0x1234);
    REQUIRE_EQ(std::to_integer<uint8_t>(buffer[0]), uint8_t{0x34});
    REQUIRE_EQ(std::to_integer<uint8_t>(buffer[1]), uint8_t{0x12});

    store_u32_le(buffer.data(), 0x89ABCDEF);
    REQUIRE_EQ(std::to_integer<uint8_t>(buffer[0]), uint8_t{0xEF});
    REQUIRE_EQ(std::to_integer<uint8_t>(buffer[3]), uint8_t{0x89});

    store_u64_le(buffer.data(), 0x0123456789ABCDEF);
    REQUIRE_EQ(std::to_integer<uint8_t>(buffer[0]), uint8_t{0xEF});
    REQUIRE_EQ(std::to_integer<uint8_t>(buffer[7]), uint8_t{0x01});

    REQUIRE_EQ(load_u16_le(buffer.data()), uint16_t{0xCDEF});
    REQUIRE_EQ(load_u32_le(buffer.data()), uint32_t{0x89ABCDEF});
    REQUIRE_EQ(load_u64_le(buffer.data()), uint64_t{0x0123456789ABCDEF});
}

TEST(byte_io_reader_writer_round_trip) {
    std::array<std::byte, 32> buffer{};
    ByteWriter writer(buffer);
    REQUIRE(writer.u16(0x1234));
    REQUIRE(writer.u32(0x89ABCDEF));
    REQUIRE(writer.u64(0x0123456789ABCDEF));

    const std::array<std::byte, 4> payload{std::byte{0xDE}, std::byte{0xAD}, std::byte{0xBE}, std::byte{0xEF}};
    REQUIRE(writer.bytes(payload));
    REQUIRE(writer.ok());
    REQUIRE_EQ(writer.position(), std::size_t{18});
    REQUIRE_EQ(writer.remaining(), std::size_t{14});

    ByteReader reader(writer.written());
    REQUIRE_EQ(reader.position(), std::size_t{0});
    REQUIRE_EQ(require_value(reader.u16()), uint16_t{0x1234});
    REQUIRE_EQ(require_value(reader.u32()), uint32_t{0x89ABCDEF});
    REQUIRE_EQ(require_value(reader.u64()), uint64_t{0x0123456789ABCDEF});

    const std::span<const std::byte> rest = require_value(reader.bytes(4));
    REQUIRE_EQ(rest.size(), std::size_t{4});
    REQUIRE_EQ(std::to_integer<uint8_t>(rest[0]), uint8_t{0xDE});
    REQUIRE_EQ(std::to_integer<uint8_t>(rest[3]), uint8_t{0xEF});

    REQUIRE(reader.ok());
    REQUIRE_EQ(reader.remaining(), std::size_t{0});
    REQUIRE(reader.rest().empty());
}

TEST(byte_io_reader_bounds) {
    const std::array<std::byte, 3> buffer{std::byte{1}, std::byte{2}, std::byte{3}};
    ByteReader reader(buffer);

    REQUIRE(!reader.u32().has_value());
    REQUIRE(!reader.ok());
    REQUIRE_EQ(reader.position(), std::size_t{0});
    REQUIRE_EQ(reader.remaining(), std::size_t{3});

    // The failure is latched: later reads fail even though data is left.
    REQUIRE(!reader.u16().has_value());

    ByteReader exact(buffer);
    REQUIRE_EQ(require_value(exact.u16()), uint16_t{0x0201});
    REQUIRE_EQ(require_value(exact.bytes(1)).size(), std::size_t{1});
    REQUIRE(!exact.bytes(1).has_value());
}

TEST(byte_io_reader_skip) {
    const std::array<std::byte, 4> buffer{std::byte{0x10}, std::byte{0x20}, std::byte{0x30}, std::byte{0x40}};
    ByteReader reader(buffer);
    REQUIRE(reader.skip(2));
    REQUIRE_EQ(reader.position(), std::size_t{2});
    REQUIRE_EQ(require_value(reader.u16()), uint16_t{0x4030});
    REQUIRE(!reader.skip(1));
}

TEST(byte_io_writer_bounds) {
    std::array<std::byte, 3> buffer{};
    ByteWriter writer(buffer);

    REQUIRE(!writer.u32(0x11223344));
    REQUIRE(!writer.ok());
    REQUIRE_EQ(writer.position(), std::size_t{0});
    REQUIRE(writer.written().empty());

    // The failure is latched.
    REQUIRE(!writer.u16(0x1122));

    std::array<std::byte, 2> exact{};
    ByteWriter exact_writer(exact);
    REQUIRE(exact_writer.u16(0xABCD));
    REQUIRE(!exact_writer.u16(0));
    REQUIRE_EQ(exact_writer.position(), std::size_t{2});
    REQUIRE_EQ(exact_writer.written().size(), std::size_t{2});
}
