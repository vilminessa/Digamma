#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace digamma::fs {

// Error categories shared by every filesystem operation in this module.
enum class IoError {
    kNone,
    kNotFound,
    kAccessDenied,
    kAlreadyExists,
    kTooLarge,
    kInvalidPath,
    kIo,
};

// Result of a filesystem operation: a category plus the raw OS error
// (GetLastError() on Windows, errno elsewhere) and a readable message.
struct IoStatus {
    IoError code = IoError::kNone;
    std::uint32_t system_error = 0;
    std::string message;

    [[nodiscard]] bool ok() const noexcept {
        return code == IoError::kNone;
    }
    explicit operator bool() const noexcept {
        return ok();
    }
};

// Maps a native error code to an IoStatus. `context` names the failed
// operation and ends up in the message.
IoStatus io_status_from_error(std::uint32_t system_error, std::string_view context);

// Default upper bound for read_all(); callers may raise it.
inline constexpr std::uint64_t kDefaultMaxReadSize = 1ULL << 30;  // 1 GiB

// Owning handle to an open file. Movable, not copyable; closes on destruction.
class FileHandle {
public:
    FileHandle() noexcept = default;
    ~FileHandle();

    FileHandle(FileHandle&& other) noexcept;
    FileHandle& operator=(FileHandle&& other) noexcept;
    FileHandle(const FileHandle&) = delete;
    FileHandle& operator=(const FileHandle&) = delete;

    // Open an existing file for reading, or create/truncate it for writing.
    // On failure the returned handle is closed and `status` explains why.
    [[nodiscard]] static FileHandle open_for_read(std::string_view utf8_path, IoStatus& status);
    [[nodiscard]] static FileHandle open_for_write(std::string_view utf8_path, IoStatus& status);

    [[nodiscard]] bool is_open() const noexcept;
    void close() noexcept;

    // Reads up to buffer.size() bytes; returns the number of bytes read, zero
    // at end of file. On error returns zero and fills `status`.
    std::size_t read(std::span<std::byte> buffer, IoStatus& status);

    // Writes the whole buffer; returns the number of bytes written.
    std::size_t write(std::span<const std::byte> data, IoStatus& status);

private:
#ifdef _WIN32
    void* handle_ = nullptr;
#else
    int fd_ = -1;
#endif
};

// Size in bytes of an existing file (or directory entry).
IoStatus file_size(std::string_view utf8_path, std::uint64_t& size);

struct ReadResult {
    IoStatus status;
    std::vector<std::byte> data;
};

// Reads the whole file. Fails with kTooLarge when the file exceeds `max_bytes`
// (checked before the buffer is allocated).
ReadResult read_all(std::string_view utf8_path, std::uint64_t max_bytes = kDefaultMaxReadSize);

// Creates or truncates the file and writes all bytes.
IoStatus write_all(std::string_view utf8_path, std::span<const std::byte> data);

// Renames `tmp_utf8_path` over `final_utf8_path`, replacing it atomically.
IoStatus atomic_replace(std::string_view tmp_utf8_path, std::string_view final_utf8_path);

}  // namespace digamma::fs
