#include "digamma/fs/walk.hpp"

#include <algorithm>
#include <utility>

#include "digamma/fs/path.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <cerrno>
#include <dirent.h>
#include <sys/stat.h>
#endif

namespace digamma::fs {
namespace {

std::string join_path(std::string_view directory, std::string_view name) {
    std::string joined(directory);
    if (!joined.empty() && joined.back() != '/') {
        joined.push_back('/');
    }
    joined.append(name);
    return joined;
}

bool path_exists(std::string_view utf8_path) {
#ifdef _WIN32
    const std::wstring wide = to_long_path(utf8_to_wide(utf8_path));
    return ::GetFileAttributesW(wide.c_str()) != INVALID_FILE_ATTRIBUTES;
#else
    struct stat info {};
    return ::stat(std::string(utf8_path).c_str(), &info) == 0;
#endif
}

#ifdef _WIN32

// FILETIME counts 100 ns ticks since 1601-01-01; shift to the Unix epoch.
std::int64_t filetime_to_unix_ns(const FILETIME& time) noexcept {
    constexpr std::int64_t kEpochOffset = 116444736000000000LL;  // 1601 -> 1970 in 100 ns
    const std::int64_t ticks =
        static_cast<std::int64_t>((static_cast<std::uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime);
    return (ticks - kEpochOffset) * 100;
}

void walk_impl(std::string_view directory, bool recursive, WalkResult& result) {
    const std::wstring pattern = to_long_path(utf8_to_wide(join_path(directory, "*")));
    WIN32_FIND_DATAW data{};
    const HANDLE find = ::FindFirstFileW(pattern.c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        const DWORD error = ::GetLastError();
        // An empty directory also reports "file not found"; that is not an error.
        if (error != ERROR_FILE_NOT_FOUND) {
            result.errors.push_back({std::string(directory), io_status_from_error(error, "walk")});
        }
        return;
    }

    std::vector<std::string> subdirectories;
    for (;;) {
        const std::wstring_view name(data.cFileName);
        if (name != L"." && name != L"..") {
            DirEntry entry;
            entry.path = join_path(directory, wide_to_utf8(name));
            entry.attributes = data.dwFileAttributes;
            entry.is_dir = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            entry.is_symlink = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            entry.size = (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
            entry.mtime_ns = filetime_to_unix_ns(data.ftLastWriteTime);
            if (entry.is_dir && !entry.is_symlink) {
                subdirectories.push_back(entry.path);
            }
            result.entries.push_back(std::move(entry));
        }
        if (!::FindNextFileW(find, &data)) {
            const DWORD error = ::GetLastError();
            if (error != ERROR_NO_MORE_FILES) {
                result.errors.push_back({std::string(directory), io_status_from_error(error, "walk")});
            }
            break;
        }
    }
    ::FindClose(find);

    if (recursive) {
        for (const std::string& subdirectory : subdirectories) {
            walk_impl(subdirectory, true, result);
        }
    }
}

#else

void walk_impl(std::string_view directory, bool recursive, WalkResult& result) {
    const std::string path(directory);
    DIR* handle = ::opendir(path.c_str());
    if (handle == nullptr) {
        result.errors.push_back({path, io_status_from_error(static_cast<std::uint32_t>(errno), "walk")});
        return;
    }

    std::vector<std::string> subdirectories;
    while (const dirent* item = ::readdir(handle)) {
        const std::string_view name(item->d_name);
        if (name == "." || name == "..") {
            continue;
        }
        DirEntry entry;
        entry.path = join_path(directory, name);
        struct stat info {};
        if (::lstat(entry.path.c_str(), &info) != 0) {
            result.errors.push_back({entry.path, io_status_from_error(static_cast<std::uint32_t>(errno), "walk")});
            continue;
        }
        entry.is_dir = S_ISDIR(info.st_mode);
        entry.is_symlink = S_ISLNK(info.st_mode);
        entry.size = static_cast<std::uint64_t>(info.st_size);
        entry.mtime_ns = static_cast<std::int64_t>(info.st_mtim.tv_sec) * 1000000000LL + info.st_mtim.tv_nsec;
        if (entry.is_dir && !entry.is_symlink) {
            subdirectories.push_back(entry.path);
        }
        result.entries.push_back(std::move(entry));
    }
    ::closedir(handle);

    if (recursive) {
        for (const std::string& subdirectory : subdirectories) {
            walk_impl(subdirectory, true, result);
        }
    }
}

#endif

bool char_equal(char left, char right, bool case_insensitive) noexcept {
    if (!case_insensitive) {
        return left == right;
    }
    const auto lower = [](char value) {
        return value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a') : value;
    };
    return lower(left) == lower(right);
}

bool match_impl(std::string_view pattern, std::string_view text, bool case_insensitive) {
    while (!pattern.empty()) {
        // "**/" matches zero or more whole directories.
        if (pattern.size() >= 3 && pattern.substr(0, 3) == "**/") {
            const std::string_view rest = pattern.substr(3);
            if (match_impl(rest, text, case_insensitive)) {
                return true;
            }
            const std::size_t slash = text.find('/');
            if (slash == std::string_view::npos) {
                return false;
            }
            text.remove_prefix(slash + 1);
            continue;
        }
        if (pattern.size() >= 2 && pattern.substr(0, 2) == "**") {
            // Matches anything, separators included.
            const std::string_view rest = pattern.substr(2);
            for (;;) {
                if (match_impl(rest, text, case_insensitive)) {
                    return true;
                }
                if (text.empty()) {
                    return false;
                }
                text.remove_prefix(1);
            }
        }
        if (pattern.front() == '*') {
            // Matches anything except a separator.
            const std::string_view rest = pattern.substr(1);
            for (;;) {
                if (match_impl(rest, text, case_insensitive)) {
                    return true;
                }
                if (text.empty() || text.front() == '/') {
                    return false;
                }
                text.remove_prefix(1);
            }
        }
        if (pattern.front() == '?') {
            if (text.empty() || text.front() == '/') {
                return false;
            }
            pattern.remove_prefix(1);
            text.remove_prefix(1);
            continue;
        }
        if (text.empty() || !char_equal(pattern.front(), text.front(), case_insensitive)) {
            return false;
        }
        pattern.remove_prefix(1);
        text.remove_prefix(1);
    }
    return text.empty();
}

}  // namespace

WalkResult walk_directory(std::string_view utf8_path, bool recursive) {
    WalkResult result;
    walk_impl(normalize_separators(utf8_path), recursive, result);
    return result;
}

bool wildcard_match(std::string_view pattern, std::string_view text, bool case_insensitive) {
    const std::string normalized_pattern = normalize_separators(pattern);
    const std::string normalized_text = normalize_separators(text);
    return match_impl(normalized_pattern, normalized_text, case_insensitive);
}

std::vector<std::string> expand_wildcards(std::string_view pattern, bool case_insensitive) {
    const std::string normalized = normalize_separators(pattern);
    std::vector<std::string> results;

    const std::size_t first_wildcard = normalized.find_first_of("*?");
    if (first_wildcard == std::string::npos) {
        if (path_exists(normalized)) {
            results.push_back(normalized);
        }
        return results;
    }

    const std::size_t last_separator = normalized.rfind('/', first_wildcard);
    const std::string base =
        last_separator == std::string::npos ? std::string(".") : normalized.substr(0, last_separator + 1);
    const std::string remainder =
        normalized.substr(last_separator == std::string::npos ? 0 : last_separator + 1);
    // A pattern spanning several segments needs the full tree below `base`.
    const bool recursive = remainder.find('/') != std::string::npos;

    const WalkResult walk = walk_directory(base, recursive);
    for (const DirEntry& entry : walk.entries) {
        std::string relative = entry.path.substr(base.size());
        while (!relative.empty() && relative.front() == '/') {
            relative.erase(0, 1);
        }
        if (wildcard_match(remainder, relative, case_insensitive)) {
            results.push_back(base == "." ? relative : entry.path);
        }
    }
    std::sort(results.begin(), results.end());
    return results;
}

}  // namespace digamma::fs
