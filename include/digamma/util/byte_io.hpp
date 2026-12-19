#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace digamma::util {

// Little-endian load/store helpers. They assemble values byte by byte, so they
// are independent of the host endianness and free of undefined behaviour
// (no reinterpret_cast, no struct casts).

[[nodiscard]] constexpr uint16_t load_u16_le(const std::byte* data) noexcept {
    const uint16_t low = std::to_integer<uint16_t>(data[0]);
    const uint16_t high = std::to_integer<uint16_t>(data[1]);
    return static_cast<uint16_t>(low | static_cast<uint16_t>(high << 8));
}

[[nodiscard]] constexpr uint32_t load_u32_le(const std::byte* data) noexcept {
    uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
        value |= static_cast<uint32_t>(std::to_integer<uint8_t>(data[index])) << (8 * index);
    }
    return value;
}

[[nodiscard]] constexpr uint64_t load_u64_le(const std::byte* data) noexcept {
    uint64_t value = 0;
    for (int index = 0; index < 8; ++index) {
        value |= static_cast<uint64_t>(std::to_integer<uint8_t>(data[index])) << (8 * index);
    }
    return value;
}

constexpr void store_u16_le(std::byte* out, uint16_t value) noexcept {
    out[0] = static_cast<std::byte>(value & 0xFFu);
    out[1] = static_cast<std::byte>((value >> 8) & 0xFFu);
}

constexpr void store_u32_le(std::byte* out, uint32_t value) noexcept {
    for (int index = 0; index < 4; ++index) {
        out[index] = static_cast<std::byte>((value >> (8 * index)) & 0xFFu);
    }
}

constexpr void store_u64_le(std::byte* out, uint64_t value) noexcept {
    for (int index = 0; index < 8; ++index) {
        out[index] = static_cast<std::byte>((value >> (8 * index)) & 0xFFu);
    }
}

// Sequential reader over a byte buffer. Every accessor checks the remaining
// size: on a short buffer it returns std::nullopt (never reads out of bounds)
// and latches the failure until ok() reports it.
class ByteReader {
public:
    explicit ByteReader(std::span<const std::byte> data) noexcept : data_(data) {}

    [[nodiscard]] std::optional<uint16_t> u16() noexcept;
    [[nodiscard]] std::optional<uint32_t> u32() noexcept;
    [[nodiscard]] std::optional<uint64_t> u64() noexcept;

    // Returns the next count bytes and advances the cursor.
    [[nodiscard]] std::optional<std::span<const std::byte>> bytes(std::size_t count) noexcept;

    [[nodiscard]] bool skip(std::size_t count) noexcept;

    [[nodiscard]] bool ok() const noexcept { return !failed_; }
    [[nodiscard]] std::size_t position() const noexcept { return cursor_; }
    [[nodiscard]] std::size_t remaining() const noexcept { return data_.size() - cursor_; }
    [[nodiscard]] std::span<const std::byte> rest() const noexcept { return data_.subspan(cursor_); }

private:
    std::span<const std::byte> data_;
    std::size_t cursor_ = 0;
    bool failed_ = false;
};

// Sequential writer into a caller-provided buffer. Writes that do not fit are
// rejected (false) and nothing is written; ok() then stays false.
class ByteWriter {
public:
    explicit ByteWriter(std::span<std::byte> buffer) noexcept : buffer_(buffer) {}

    [[nodiscard]] bool u16(uint16_t value) noexcept;
    [[nodiscard]] bool u32(uint32_t value) noexcept;
    [[nodiscard]] bool u64(uint64_t value) noexcept;
    [[nodiscard]] bool bytes(std::span<const std::byte> data) noexcept;

    [[nodiscard]] bool ok() const noexcept { return !failed_; }
    [[nodiscard]] std::size_t position() const noexcept { return cursor_; }
    [[nodiscard]] std::size_t remaining() const noexcept { return buffer_.size() - cursor_; }
    [[nodiscard]] std::span<const std::byte> written() const noexcept { return buffer_.first(cursor_); }

private:
    [[nodiscard]] bool ensure(std::size_t count) noexcept;

    std::span<std::byte> buffer_;
    std::size_t cursor_ = 0;
    bool failed_ = false;
};

}  // namespace digamma::util
