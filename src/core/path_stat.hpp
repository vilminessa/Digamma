#pragma once

// Internal single-path stat and mtime helpers. The fs module only exposes the
// directory walk, so the core layer wraps the platform calls it needs here.

#include <cstdint>
#include <string_view>

namespace digamma::core::detail {

struct PathStat {
    bool exists = false;
    bool is_dir = false;
    bool is_symlink = false;       // reparse point / symbolic link
    std::uint64_t size = 0;
    std::int64_t mtime_ns = 0;     // ns since the Unix epoch UTC
    std::uint32_t attributes = 0;  // DOS attribute bits (0 elsewhere)
};

// lstat-style: a symbolic link is reported, never followed.
[[nodiscard]] PathStat stat_path(std::string_view utf8_path);

// Sets the last write time. Best effort: returns false when the platform call
// fails. Directories are accepted.
[[nodiscard]] bool set_mtime_ns(std::string_view utf8_path, std::int64_t mtime_ns);

}  // namespace digamma::core::detail
