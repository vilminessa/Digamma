#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace digamma::fs {

// Paths are UTF-8 std::string inside the program and in the archive, always
// with '/' as the separator. '\\' only exists at the Win32 boundary and in
// input that must be sanitized (see classify_relative_path).

// Canonical separator used everywhere except the Win32 API calls.
inline constexpr char kSeparator = '/';

// MAX_PATH on Windows: the longest path the classic API accepts without the
// "\\?\" prefix.
inline constexpr std::size_t kMaxPathLength = 260;

// UTF-8 <-> wide conversion at the Win32 boundary. On Windows the wide string
// is UTF-16 and the conversion goes through MultiByteToWideChar /
// WideCharToMultiByte with CP_UTF8; elsewhere wchar_t is the platform's wide
// character type (UTF-32 on most POSIX systems).
std::wstring utf8_to_wide(std::string_view utf8);
std::string wide_to_utf8(std::wstring_view wide);

// Replaces every '\\' with '/' so a path gets the canonical in-program form.
std::string normalize_separators(std::string_view path);

// True for rooted paths: "/x", "\\x", "C:/x", "C:\\x" or "//server/share".
bool is_absolute(std::string_view path);

// Uppercase drive letter of "C:..." style paths, otherwise std::nullopt.
std::optional<char> drive_letter(std::string_view path);

// Why a path is rejected for extraction, or kOk when it is safe.
enum class RelativePathKind {
    kOk,
    kEmpty,        // empty path or an empty segment ("a//b")
    kAbsolute,     // rooted path such as "/etc/passwd" or "\\evil"
    kDrive,        // drive letter, absolute or not ("C:\\x", "c:file")
    kUnc,          // "//server/share"
    kDotdot,       // ".." segment
    kReserved,     // Windows device name (CON, PRN, AUX, NUL, COM1-9, LPT1-9)
    kTrailingDot,  // segment ending with '.' (includes "." itself)
    kTrailingSpace,
    kInvalidChar,  // characters invalid on Windows, including ':' (NTFS streams)
};

// Checks that `path` can be joined to an extraction directory without escaping
// it. Both '/' and '\\' are treated as separators. One trailing separator is
// allowed so directory entries such as "dir/" classify as kOk.
RelativePathKind classify_relative_path(std::string_view path);

// Returns a "\\?\"-prefixed form of an absolute path that reaches beyond
// MAX_PATH. Short, relative or already-prefixed paths are returned unchanged.
// On non-Windows platforms this returns the input.
std::wstring to_long_path(std::wstring_view path);

}  // namespace digamma::fs
