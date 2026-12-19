#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "digamma/fs/file_io.hpp"

namespace digamma::fs {

// One entry produced by walk_directory(). Paths are UTF-8 with '/'.
struct DirEntry {
    std::string path;
    bool is_dir = false;
    bool is_symlink = false;       // reparse point / symbolic link
    std::uint64_t size = 0;
    std::int64_t mtime_ns = 0;     // last write time, ns since Unix epoch UTC
    std::uint32_t attributes = 0;  // DOS attribute bits (Windows)
};

// A per-entry failure collected during a walk.
struct WalkError {
    std::string path;
    IoStatus status;
};

// Walking never throws: entries that could not be read end up in `errors`.
struct WalkResult {
    std::vector<DirEntry> entries;
    std::vector<WalkError> errors;
};

// Lists the contents of `utf8_path` without "." and "..". Reparse points are
// reported but never followed, so recursion cannot loop. Unreadable
// subdirectories are reported in `errors` and do not abort the walk.
WalkResult walk_directory(std::string_view utf8_path, bool recursive);

// Matching is case-insensitive by default on Windows, where the filesystem is.
#ifdef _WIN32
inline constexpr bool kCaseInsensitiveByDefault = true;
#else
inline constexpr bool kCaseInsensitiveByDefault = false;
#endif

// Glob matching with '*', '?' and "**". A single '*' never crosses a '/';
// "**" matches across separators and "**/" may match zero directories.
bool wildcard_match(std::string_view pattern, std::string_view text,
                    bool case_insensitive = kCaseInsensitiveByDefault);

// Expands a filesystem pattern to existing paths. The directory part before
// the first wildcard is walked (recursively when the rest of the pattern spans
// separators) and every entry is matched against the whole pattern. The result
// is sorted; a missing base directory yields an empty list.
std::vector<std::string> expand_wildcards(std::string_view pattern,
                                         bool case_insensitive = kCaseInsensitiveByDefault);

}  // namespace digamma::fs
