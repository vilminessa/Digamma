#include "digamma/format/byte_source.hpp"

#include <limits>
#include <utility>

namespace digamma::format {

Result<std::vector<std::byte>> ByteSource::read_bytes(uint64_t offset, uint64_t length) noexcept {
    if (length > std::numeric_limits<std::size_t>::max()) {
        return FormatError::kTooLarge;
    }
    std::vector<std::byte> out(static_cast<std::size_t>(length));
    if (const FormatError error = read(offset, out); error != FormatError::kOk) {
        return error;
    }
    return out;
}

uint64_t SpanByteSource::size() const noexcept {
    return data_.size();
}

FormatError SpanByteSource::read(uint64_t offset, std::span<std::byte> out) noexcept {
    if (offset > data_.size() || out.size() > data_.size() - offset) {
        return FormatError::kOffsetOutOfRange;
    }
    for (std::size_t index = 0; index < out.size(); ++index) {
        out[index] = data_[static_cast<std::size_t>(offset) + index];
    }
    return FormatError::kOk;
}

FileByteSource::FileByteSource(std::ifstream stream, uint64_t size) noexcept
    : stream_(std::move(stream)), size_(size) {}

uint64_t FileByteSource::size() const noexcept {
    return size_;
}

FormatError FileByteSource::read(uint64_t offset, std::span<std::byte> out) noexcept {
    if (offset > size_ || out.size() > size_ - offset) {
        return FormatError::kOffsetOutOfRange;
    }
    if (out.empty()) {
        return FormatError::kOk;
    }
    stream_.clear();
    stream_.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!stream_) {
        return FormatError::kIoError;
    }
    stream_.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()));
    if (stream_.gcount() != static_cast<std::streamsize>(out.size())) {
        return FormatError::kIoError;
    }
    return FormatError::kOk;
}

std::unique_ptr<ByteSource> make_span_source(std::span<const std::byte> data) {
    return std::make_unique<SpanByteSource>(data);
}

Result<std::unique_ptr<ByteSource>> open_file_source(const std::filesystem::path& path) noexcept {
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    if (!stream) {
        return FormatError::kIoError;
    }
    const std::streamoff end = stream.tellg();
    if (end < 0) {
        return FormatError::kIoError;
    }
    stream.seekg(0, std::ios::beg);
    return std::unique_ptr<ByteSource>(new FileByteSource(std::move(stream), static_cast<uint64_t>(end)));
}

}  // namespace digamma::format
