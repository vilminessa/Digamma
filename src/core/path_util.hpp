#pragma once

// Internal UTF-8 <-> std::filesystem::path conversions. The core layer keeps
// every path as UTF-8 text internally (like the fs module); filesystem paths
// only exist at the boundary.

#include <filesystem>
#include <string>
#include <string_view>

#include "digamma/fs/path.hpp"

namespace digamma::core::detail {

inline std::string path_to_utf8(const std::filesystem::path& path) {
#ifdef _WIN32
    return fs::wide_to_utf8(path.native());
#else
    return path.native();
#endif
}

inline std::filesystem::path path_from_utf8(std::string_view utf8) {
#ifdef _WIN32
    return std::filesystem::path(fs::utf8_to_wide(utf8));
#else
    return std::filesystem::path(std::string(utf8));
#endif
}

}  // namespace digamma::core::detail
