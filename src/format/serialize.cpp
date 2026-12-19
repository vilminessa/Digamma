#include "digamma/format/serialize.hpp"

#include <array>

#include "digamma/util/byte_io.hpp"
#include "digamma/util/varint.hpp"

namespace digamma::format {

void BufferWriter::u8(uint8_t value) {
    data_.push_back(static_cast<std::byte>(value));
}

void BufferWriter::u16(uint16_t value) {
    std::array<std::byte, 2> buffer{};
    util::store_u16_le(buffer.data(), value);
    data_.insert(data_.end(), buffer.begin(), buffer.end());
}

void BufferWriter::u32(uint32_t value) {
    std::array<std::byte, 4> buffer{};
    util::store_u32_le(buffer.data(), value);
    data_.insert(data_.end(), buffer.begin(), buffer.end());
}

void BufferWriter::u64(uint64_t value) {
    std::array<std::byte, 8> buffer{};
    util::store_u64_le(buffer.data(), value);
    data_.insert(data_.end(), buffer.begin(), buffer.end());
}

void BufferWriter::i64(int64_t value) {
    u64(static_cast<uint64_t>(value));
}

void BufferWriter::varint(uint64_t value) {
    std::array<std::byte, util::kMaxVarintBytes> buffer{};
    const std::size_t written = util::encode_varint(value, buffer);
    data_.insert(data_.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(written));
}

void BufferWriter::zigzag(int64_t value) {
    varint(util::zigzag_encode(value));
}

void BufferWriter::bytes(std::span<const std::byte> data) {
    data_.insert(data_.end(), data.begin(), data.end());
}

void BufferWriter::zeros(std::size_t count) {
    data_.insert(data_.end(), count, std::byte{0});
}

BufferReader::BufferReader(std::span<const std::byte> data) noexcept : data_(data) {}

bool BufferReader::u8(uint8_t& out) noexcept {
    const std::optional<std::span<const std::byte>> chunk = bytes(1);
    if (!chunk) {
        return false;
    }
    out = std::to_integer<uint8_t>((*chunk)[0]);
    return true;
}

bool BufferReader::u16(uint16_t& out) noexcept {
    const std::optional<std::span<const std::byte>> chunk = bytes(2);
    if (!chunk) {
        return false;
    }
    out = util::load_u16_le(chunk->data());
    return true;
}

bool BufferReader::u32(uint32_t& out) noexcept {
    const std::optional<std::span<const std::byte>> chunk = bytes(4);
    if (!chunk) {
        return false;
    }
    out = util::load_u32_le(chunk->data());
    return true;
}

bool BufferReader::u64(uint64_t& out) noexcept {
    const std::optional<std::span<const std::byte>> chunk = bytes(8);
    if (!chunk) {
        return false;
    }
    out = util::load_u64_le(chunk->data());
    return true;
}

bool BufferReader::i64(int64_t& out) noexcept {
    uint64_t raw = 0;
    if (!u64(raw)) {
        return false;
    }
    out = static_cast<int64_t>(raw);
    return true;
}

std::optional<uint64_t> BufferReader::varint() noexcept {
    if (failed_) {
        return std::nullopt;
    }
    std::size_t offset = 0;
    const std::optional<uint64_t> value = util::decode_varint(rest(), offset);
    if (!value) {
        failed_ = true;
        return std::nullopt;
    }
    // The format requires canonical LEB128: no overlong encodings.
    if (util::varint_size(*value) != offset) {
        failed_ = true;
        return std::nullopt;
    }
    cursor_ += offset;
    return value;
}

std::optional<int64_t> BufferReader::zigzag() noexcept {
    const std::optional<uint64_t> value = varint();
    if (!value) {
        return std::nullopt;
    }
    return util::zigzag_decode(*value);
}

std::optional<std::span<const std::byte>> BufferReader::bytes(std::size_t count) noexcept {
    if (failed_ || count > remaining()) {
        failed_ = true;
        return std::nullopt;
    }
    const std::span<const std::byte> chunk = data_.subspan(cursor_, count);
    cursor_ += count;
    return chunk;
}

bool BufferReader::skip(std::size_t count) noexcept {
    return bytes(count).has_value();
}

std::span<const std::byte> BufferReader::rest() const noexcept {
    return data_.subspan(cursor_);
}

std::size_t BufferReader::remaining() const noexcept {
    return data_.size() - cursor_;
}

std::size_t BufferReader::position() const noexcept {
    return cursor_;
}

bool BufferReader::ok() const noexcept {
    return !failed_;
}

}  // namespace digamma::format
