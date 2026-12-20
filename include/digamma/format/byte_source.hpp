#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <vector>

#include "digamma/format/errors.hpp"

namespace digamma::format {

// Minimal random-access byte source shared by every .v6 parser (format reader
// and core archive reader). Reads never cross the end of the source: the
// caller sees kOffsetOutOfRange instead of out-of-bounds access.
class ByteSource {
public:
    ByteSource() = default;
    ByteSource(const ByteSource&) = delete;
    ByteSource& operator=(const ByteSource&) = delete;
    virtual ~ByteSource() = default;

    [[nodiscard]] virtual uint64_t size() const noexcept = 0;

    // Fills `out` completely. Returns kOk, kOffsetOutOfRange or kIoError.
    [[nodiscard]] virtual FormatError read(uint64_t offset, std::span<std::byte> out) noexcept = 0;

    // Reads `length` bytes into an owned buffer.
    [[nodiscard]] Result<std::vector<std::byte>> read_bytes(uint64_t offset, uint64_t length) noexcept;
};

// Views caller-owned memory. The span must outlive the source.
class SpanByteSource final : public ByteSource {
public:
    explicit SpanByteSource(std::span<const std::byte> data) noexcept : data_(data) {}

    [[nodiscard]] uint64_t size() const noexcept override;
    [[nodiscard]] FormatError read(uint64_t offset, std::span<std::byte> out) noexcept override;

private:
    std::span<const std::byte> data_;
};

// Reads a file through std::ifstream with seek/read. No platform API leaks into
// the format layer.
class FileByteSource final : public ByteSource {
public:
    FileByteSource(std::ifstream stream, uint64_t size) noexcept;

    [[nodiscard]] uint64_t size() const noexcept override;
    [[nodiscard]] FormatError read(uint64_t offset, std::span<std::byte> out) noexcept override;

private:
    std::ifstream stream_;
    uint64_t size_ = 0;
};

[[nodiscard]] std::unique_ptr<ByteSource> make_span_source(std::span<const std::byte> data);

[[nodiscard]] Result<std::unique_ptr<ByteSource>> open_file_source(const std::filesystem::path& path) noexcept;

}  // namespace digamma::format
