#include "path_stat.hpp"

#include "digamma/fs/path.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace digamma::core::detail {
namespace {

#ifdef _WIN32

// FILETIME counts 100 ns ticks since 1601-01-01; shift to the Unix epoch.
constexpr std::int64_t kEpochOffsetTicks = 116444736000000000LL;  // 1601 -> 1970 in 100 ns

std::int64_t filetime_to_unix_ns(const FILETIME& time) noexcept {
    const std::int64_t ticks =
        static_cast<std::int64_t>((static_cast<std::uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime);
    return (ticks - kEpochOffsetTicks) * 100;
}

FILETIME unix_ns_to_filetime(std::int64_t ns) noexcept {
    const std::int64_t ticks = ns / 100 + kEpochOffsetTicks;
    FILETIME time{};
    time.dwLowDateTime = static_cast<DWORD>(static_cast<std::uint64_t>(ticks) & 0xFFFFFFFFu);
    time.dwHighDateTime = static_cast<DWORD>(static_cast<std::uint64_t>(ticks) >> 32);
    return time;
}

#endif

}  // namespace

PathStat stat_path(std::string_view utf8_path) {
    PathStat result;
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA info{};
    const std::wstring wide = fs::to_long_path(fs::utf8_to_wide(utf8_path));
    if (!::GetFileAttributesExW(wide.c_str(), GetFileExInfoStandard, &info)) {
        return result;
    }
    result.exists = true;
    result.attributes = info.dwFileAttributes;
    result.is_dir = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    result.is_symlink = (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    result.size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    result.mtime_ns = filetime_to_unix_ns(info.ftLastWriteTime);
#else
    struct stat info {};
    const std::string path(utf8_path);
    if (::lstat(path.c_str(), &info) != 0) {
        return result;
    }
    result.exists = true;
    result.is_dir = S_ISDIR(info.st_mode);
    result.is_symlink = S_ISLNK(info.st_mode);
    result.size = static_cast<std::uint64_t>(info.st_size);
    result.mtime_ns = static_cast<std::int64_t>(info.st_mtim.tv_sec) * 1000000000LL + info.st_mtim.tv_nsec;
#endif
    return result;
}

bool set_mtime_ns(std::string_view utf8_path, std::int64_t mtime_ns) {
#ifdef _WIN32
    const std::wstring wide = fs::to_long_path(fs::utf8_to_wide(utf8_path));
    const HANDLE handle = ::CreateFileW(wide.c_str(), FILE_WRITE_ATTRIBUTES,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                       OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    const FILETIME time = unix_ns_to_filetime(mtime_ns);
    const BOOL ok = ::SetFileTime(handle, nullptr, nullptr, &time);
    ::CloseHandle(handle);
    return ok != 0;
#else
    const std::string path(utf8_path);
    timespec times[2] = {};
    times[0].tv_nsec = UTIME_OMIT;  // atime untouched
    times[1].tv_sec = static_cast<time_t>(mtime_ns / 1000000000LL);
    times[1].tv_nsec = static_cast<long>(mtime_ns % 1000000000LL);
    return ::utimensat(AT_FDCWD, path.c_str(), times, 0) == 0;
#endif
}

}  // namespace digamma::core::detail
