#include "digamma/util/byte_io.hpp"

namespace digamma::util {

std::optional<uint16_t> ByteReader::u16() noexcept {
    const std::optional<std::span<const std::byte>> chunk = bytes(2);
    if (!chunk) {
        return std::nullopt;
    }
    return load_u16_le(chunk->data());
}

std::optional<uint32_t> ByteReader::u32() noexcept {
    const std::optional<std::span<const std::byte>> chunk = bytes(4);
    if (!chunk) {
        return std::nullopt;
    }
    return load_u32_le(chunk->data());
}

std::optional<uint64_t> ByteReader::u64() noexcept {
    const std::optional<std::span<const std::byte>> chunk = bytes(8);
    if (!chunk) {
        return std::nullopt;
    }
    return load_u64_le(chunk->data());
}

std::optional<std::span<const std::byte>> ByteReader::bytes(std::size_t count) noexcept {
    if (failed_ || count > remaining()) {
        failed_ = true;
        return std::nullopt;
    }
    const std::span<const std::byte> chunk = data_.subspan(cursor_, count);
    cursor_ += count;
    return chunk;
}

bool ByteReader::skip(std::size_t count) noexcept {
    return bytes(count).has_value();
}

bool ByteWriter::ensure(std::size_t count) noexcept {
    if (failed_ || count > remaining()) {
        failed_ = true;
        return false;
    }
    return true;
}

bool ByteWriter::u16(uint16_t value) noexcept {
    if (!ensure(2)) {
        return false;
    }
    store_u16_le(buffer_.data() + cursor_, value);
    cursor_ += 2;
    return true;
}

bool ByteWriter::u32(uint32_t value) noexcept {
    if (!ensure(4)) {
        return false;
    }
    store_u32_le(buffer_.data() + cursor_, value);
    cursor_ += 4;
    return true;
}

bool ByteWriter::u64(uint64_t value) noexcept {
    if (!ensure(8)) {
        return false;
    }
    store_u64_le(buffer_.data() + cursor_, value);
    cursor_ += 8;
    return true;
}

bool ByteWriter::bytes(std::span<const std::byte> data) noexcept {
    if (!ensure(data.size())) {
        return false;
    }
    for (std::size_t index = 0; index < data.size(); ++index) {
        buffer_[cursor_ + index] = data[index];
    }
    cursor_ += data.size();
    return true;
}

}  // namespace digamma::util
