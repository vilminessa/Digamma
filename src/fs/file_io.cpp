#include "digamma/fs/file_io.hpp"

#include <algorithm>
#include <utility>

#include "digamma/fs/path.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace digamma::fs {

IoStatus io_status_from_error(std::uint32_t system_error, std::string_view context) {
    IoStatus status;
    status.system_error = system_error;
#ifdef _WIN32
    switch (system_error) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_INVALID_DRIVE:
        case ERROR_BAD_NETPATH:
            status.code = IoError::kNotFound;
            break;
        case ERROR_ACCESS_DENIED:
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
            status.code = IoError::kAccessDenied;
            break;
        case ERROR_ALREADY_EXISTS:
        case ERROR_FILE_EXISTS:
            status.code = IoError::kAlreadyExists;
            break;
        case ERROR_FILE_TOO_LARGE:
        case ERROR_DISK_FULL:
            status.code = IoError::kTooLarge;
            break;
        case ERROR_INVALID_NAME:
        case ERROR_BAD_PATHNAME:
        case ERROR_FILENAME_EXCED_RANGE:
        case ERROR_INVALID_HANDLE:
            status.code = IoError::kInvalidPath;
            break;
        default:
            status.code = IoError::kIo;
            break;
    }
    status.message = std::string(context) + " failed (win32 error " + std::to_string(system_error) + ')';
#else
    switch (system_error) {
        case ENOENT:
        case ENOTDIR:
            status.code = IoError::kNotFound;
            break;
        case EACCES:
        case EPERM:
        case EROFS:
            status.code = IoError::kAccessDenied;
            break;
        case EEXIST:
            status.code = IoError::kAlreadyExists;
            break;
        case EFBIG:
        case ENOSPC:
            status.code = IoError::kTooLarge;
            break;
        case EINVAL:
        case ENAMETOOLONG:
            status.code = IoError::kInvalidPath;
            break;
        default:
            status.code = IoError::kIo;
            break;
    }
    status.message = std::string(context) + " failed (errno " + std::to_string(system_error) + ')';
#endif
    return status;
}

// --- FileHandle -------------------------------------------------------------

FileHandle::~FileHandle() {
    close();
}

FileHandle::FileHandle(FileHandle&& other) noexcept {
#ifdef _WIN32
    handle_ = std::exchange(other.handle_, nullptr);
#else
    fd_ = std::exchange(other.fd_, -1);
#endif
}

FileHandle& FileHandle::operator=(FileHandle&& other) noexcept {
    if (this != &other) {
        close();
#ifdef _WIN32
        handle_ = std::exchange(other.handle_, nullptr);
#else
        fd_ = std::exchange(other.fd_, -1);
#endif
    }
    return *this;
}

bool FileHandle::is_open() const noexcept {
#ifdef _WIN32
    return handle_ != nullptr;
#else
    return fd_ >= 0;
#endif
}

void FileHandle::close() noexcept {
#ifdef _WIN32
    if (handle_ != nullptr) {
        ::CloseHandle(handle_);
        handle_ = nullptr;
    }
#else
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
#endif
}

FileHandle FileHandle::open_for_read(std::string_view utf8_path, IoStatus& status) {
    FileHandle handle;
#ifdef _WIN32
    const std::wstring wide = to_long_path(utf8_to_wide(utf8_path));
    const HANDLE native = ::CreateFileW(wide.c_str(), GENERIC_READ,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (native == INVALID_HANDLE_VALUE) {
        status = io_status_from_error(::GetLastError(), "open for read");
        return handle;
    }
    handle.handle_ = native;
#else
    const std::string path(utf8_path);
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        status = io_status_from_error(static_cast<std::uint32_t>(errno), "open for read");
        return handle;
    }
    handle.fd_ = fd;
#endif
    status = {};
    return handle;
}

FileHandle FileHandle::open_for_write(std::string_view utf8_path, IoStatus& status) {
    FileHandle handle;
#ifdef _WIN32
    const std::wstring wide = to_long_path(utf8_to_wide(utf8_path));
    const HANDLE native = ::CreateFileW(wide.c_str(), GENERIC_WRITE,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (native == INVALID_HANDLE_VALUE) {
        status = io_status_from_error(::GetLastError(), "open for write");
        return handle;
    }
    handle.handle_ = native;
#else
    const std::string path(utf8_path);
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        status = io_status_from_error(static_cast<std::uint32_t>(errno), "open for write");
        return handle;
    }
    handle.fd_ = fd;
#endif
    status = {};
    return handle;
}

std::size_t FileHandle::read(std::span<std::byte> buffer, IoStatus& status) {
    if (!is_open()) {
        status = IoStatus{IoError::kIo, 0, "read on a closed handle"};
        return 0;
    }
    if (buffer.empty()) {
        status = {};
        return 0;
    }
#ifdef _WIN32
    const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(buffer.size(), 0xFFFFFFFFu));
    DWORD received = 0;
    if (!::ReadFile(handle_, buffer.data(), chunk, &received, nullptr)) {
        status = io_status_from_error(::GetLastError(), "read");
        return 0;
    }
    status = {};
    return static_cast<std::size_t>(received);
#else
    std::size_t total = 0;
    while (total < buffer.size()) {
        const ssize_t received = ::read(fd_, buffer.data() + total, buffer.size() - total);
        if (received < 0) {
            if (errno == EINTR) {
                continue;
            }
            status = io_status_from_error(static_cast<std::uint32_t>(errno), "read");
            return total;
        }
        if (received == 0) {
            break;
        }
        total += static_cast<std::size_t>(received);
    }
    status = {};
    return total;
#endif
}

std::size_t FileHandle::write(std::span<const std::byte> data, IoStatus& status) {
    if (!is_open()) {
        status = IoStatus{IoError::kIo, 0, "write on a closed handle"};
        return 0;
    }
#ifdef _WIN32
    std::size_t total = 0;
    while (total < data.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(data.size() - total, 0xFFFFFFFFu));
        DWORD written = 0;
        if (!::WriteFile(handle_, data.data() + total, chunk, &written, nullptr)) {
            status = io_status_from_error(::GetLastError(), "write");
            return total;
        }
        if (written == 0) {
            break;
        }
        total += static_cast<std::size_t>(written);
    }
    status = {};
    return total;
#else
    std::size_t total = 0;
    while (total < data.size()) {
        const ssize_t written = ::write(fd_, data.data() + total, data.size() - total);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            status = io_status_from_error(static_cast<std::uint32_t>(errno), "write");
            return total;
        }
        total += static_cast<std::size_t>(written);
    }
    status = {};
    return total;
#endif
}

// --- Free functions ---------------------------------------------------------

IoStatus file_size(std::string_view utf8_path, std::uint64_t& size) {
    size = 0;
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA info{};
    const std::wstring wide = to_long_path(utf8_to_wide(utf8_path));
    if (!::GetFileAttributesExW(wide.c_str(), GetFileExInfoStandard, &info)) {
        return io_status_from_error(::GetLastError(), "file_size");
    }
    size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
#else
    struct stat info {};
    if (::stat(std::string(utf8_path).c_str(), &info) != 0) {
        return io_status_from_error(static_cast<std::uint32_t>(errno), "file_size");
    }
    size = static_cast<std::uint64_t>(info.st_size);
#endif
    return {};
}

ReadResult read_all(std::string_view utf8_path, std::uint64_t max_bytes) {
    ReadResult result;

    std::uint64_t size = 0;
    result.status = file_size(utf8_path, size);
    if (!result.status.ok()) {
        return result;
    }
    if (size > max_bytes) {
        result.status = IoStatus{IoError::kTooLarge, 0, "file exceeds the read limit"};
        return result;
    }

    IoStatus status;
    FileHandle handle = FileHandle::open_for_read(utf8_path, status);
    if (!status.ok()) {
        result.status = std::move(status);
        return result;
    }

    result.data.resize(static_cast<std::size_t>(size));
    std::size_t total = 0;
    while (total < result.data.size()) {
        const std::size_t received =
            handle.read(std::span<std::byte>(result.data).subspan(total), status);
        if (!status.ok()) {
            result.status = std::move(status);
            result.data.clear();
            return result;
        }
        if (received == 0) {
            break;
        }
        total += received;
    }
    result.data.resize(total);
    return result;
}

IoStatus write_all(std::string_view utf8_path, std::span<const std::byte> data) {
    IoStatus status;
    FileHandle handle = FileHandle::open_for_write(utf8_path, status);
    if (!status.ok()) {
        return status;
    }
    const std::size_t written = handle.write(data, status);
    if (!status.ok()) {
        return status;
    }
    if (written != data.size()) {
        return IoStatus{IoError::kIo, 0, "short write"};
    }
    return status;
}

IoStatus atomic_replace(std::string_view tmp_utf8_path, std::string_view final_utf8_path) {
#ifdef _WIN32
    const std::wstring from = to_long_path(utf8_to_wide(tmp_utf8_path));
    const std::wstring to = to_long_path(utf8_to_wide(final_utf8_path));
    if (!::MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return io_status_from_error(::GetLastError(), "atomic_replace");
    }
#else
    const std::string from(tmp_utf8_path);
    const std::string to(final_utf8_path);
    if (::rename(from.c_str(), to.c_str()) != 0) {
        return io_status_from_error(static_cast<std::uint32_t>(errno), "atomic_replace");
    }
#endif
    return {};
}

}  // namespace digamma::fs
