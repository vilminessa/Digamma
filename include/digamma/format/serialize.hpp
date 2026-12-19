#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace digamma::format {

// Growable little-endian writer used to assemble variable-length payloads
// (TOC, PATHX, META, EXTENTS, EXTRA). Multi-byte values are written byte by
// byte, never through a struct cast.
class BufferWriter {
public:
    void u8(uint8_t value);
    void u16(uint16_t value);
    void u32(uint32_t value);
    void u64(uint64_t value);
    void i64(int64_t value);

    // LEB128 and ZigZag, matching digamma::util.
    void varint(uint64_t value);
    void zigzag(int64_t value);

    void bytes(std::span<const std::byte> data);
    void zeros(std::size_t count);

    void reserve(std::size_t capacity) { data_.reserve(capacity); }

    [[nodiscard]] const std::vector<std::byte>& data() const noexcept { return data_; }
    [[nodiscard]] std::size_t size() const noexcept { return data_.size(); }
    [[nodiscard]] std::vector<std::byte> take() { return std::move(data_); }

private:
    std::vector<std::byte> data_;
};

// Bounds-checked little-endian reader over a span. A failed read latches and
// every later accessor keeps failing; varint() additionally rejects
// non-canonical LEB128 through digamma::util.
class BufferReader {
public:
    explicit BufferReader(std::span<const std::byte> data) noexcept;

    [[nodiscard]] bool u8(uint8_t& out) noexcept;
    [[nodiscard]] bool u16(uint16_t& out) noexcept;
    [[nodiscard]] bool u32(uint32_t& out) noexcept;
    [[nodiscard]] bool u64(uint64_t& out) noexcept;
    [[nodiscard]] bool i64(int64_t& out) noexcept;

    [[nodiscard]] std::optional<uint64_t> varint() noexcept;
    [[nodiscard]] std::optional<int64_t> zigzag() noexcept;

    [[nodiscard]] std::optional<std::span<const std::byte>> bytes(std::size_t count) noexcept;
    [[nodiscard]] bool skip(std::size_t count) noexcept;

    [[nodiscard]] std::span<const std::byte> rest() const noexcept;
    [[nodiscard]] std::size_t remaining() const noexcept;
    [[nodiscard]] std::size_t position() const noexcept;
    [[nodiscard]] bool ok() const noexcept;

private:
    std::span<const std::byte> data_;
    std::size_t cursor_ = 0;
    bool failed_ = false;
};

}  // namespace digamma::format
