#include "digamma/fs/path.hpp"

#include <cstdint>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace digamma::fs {
namespace {

bool is_ascii_letter(char value) noexcept {
    return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z');
}

bool is_separator(char value) noexcept {
    return value == '/' || value == '\\';
}

bool equals_ascii_case_insensitive(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.size(); ++index) {
        char a = left[index];
        char b = right[index];
        if (a >= 'A' && a <= 'Z') {
            a = static_cast<char>(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = static_cast<char>(b - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}

// Windows device names are reserved with and without an extension, in any
// case, and trailing spaces are ignored by the OS ("CON.txt", "nul.tar").
bool is_reserved_name(std::string_view segment) noexcept {
    std::string_view base = segment.substr(0, segment.find('.'));
    while (!base.empty() && base.back() == ' ') {
        base.remove_suffix(1);
    }
    if (equals_ascii_case_insensitive(base, "CON") || equals_ascii_case_insensitive(base, "PRN") ||
        equals_ascii_case_insensitive(base, "AUX") || equals_ascii_case_insensitive(base, "NUL") ||
        equals_ascii_case_insensitive(base, "CONIN$") || equals_ascii_case_insensitive(base, "CONOUT$")) {
        return true;
    }
    if (base.size() == 4) {
        const bool prefix = equals_ascii_case_insensitive(base.substr(0, 3), "COM") ||
                            equals_ascii_case_insensitive(base.substr(0, 3), "LPT");
        return prefix && base[3] >= '1' && base[3] <= '9';
    }
    return false;
}

bool has_invalid_char(std::string_view segment) noexcept {
    for (const char value : segment) {
        const auto byte = static_cast<unsigned char>(value);
        if (byte < 0x20) {
            return true;
        }
        switch (value) {
            case '<':
            case '>':
            case ':':
            case '"':
            case '|':
            case '?':
            case '*':
                return true;
            default:
                break;
        }
    }
    return false;
}

#ifndef _WIN32
// UTF-8 codec used where there is no MultiByteToWideChar. Windows uses the
// Win32 API directly, see below.

char32_t decode_utf8(std::string_view text, std::size_t& offset) noexcept {
    const auto lead = static_cast<unsigned char>(text[offset++]);
    if (lead < 0x80) {
        return lead;
    }
    int extra = 0;
    char32_t value = 0;
    if ((lead & 0xE0) == 0xC0) {
        extra = 1;
        value = lead & 0x1F;
    } else if ((lead & 0xF0) == 0xE0) {
        extra = 2;
        value = lead & 0x0F;
    } else if ((lead & 0xF8) == 0xF0) {
        extra = 3;
        value = lead & 0x07;
    } else {
        return 0xFFFD;
    }
    if (offset + static_cast<std::size_t>(extra) > text.size()) {
        offset = text.size();
        return 0xFFFD;
    }
    for (int index = 0; index < extra; ++index) {
        const auto next = static_cast<unsigned char>(text[offset++]);
        if ((next & 0xC0) != 0x80) {
            return 0xFFFD;
        }
        value = (value << 6) | (next & 0x3F);
    }
    return value;
}

void append_utf8(std::string& out, char32_t code) {
    if (code < 0x80) {
        out.push_back(static_cast<char>(code));
    } else if (code < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (code >> 6)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else if (code < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (code >> 12)));
        out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (code >> 18)));
        out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    }
}
#endif

}  // namespace

#ifdef _WIN32

std::wstring utf8_to_wide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int length = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (length <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), length);
    return wide;
}

std::string wide_to_utf8(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    const int length = ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0,
                                            nullptr, nullptr);
    if (length <= 0) {
        return {};
    }
    std::string utf8(static_cast<std::size_t>(length), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(), length, nullptr,
                         nullptr);
    return utf8;
}

#else

std::wstring utf8_to_wide(std::string_view utf8) {
    std::wstring wide;
    std::size_t offset = 0;
    while (offset < utf8.size()) {
        const char32_t code = decode_utf8(utf8, offset);
        if constexpr (sizeof(wchar_t) == 2) {
            if (code >= 0x10000) {
                const char32_t adjusted = code - 0x10000;
                wide.push_back(static_cast<wchar_t>(0xD800 + (adjusted >> 10)));
                wide.push_back(static_cast<wchar_t>(0xDC00 + (adjusted & 0x3FF)));
            } else {
                wide.push_back(static_cast<wchar_t>(code));
            }
        } else {
            wide.push_back(static_cast<wchar_t>(code));
        }
    }
    return wide;
}

std::string wide_to_utf8(std::wstring_view wide) {
    std::string utf8;
    for (std::size_t index = 0; index < wide.size(); ++index) {
        char32_t code = static_cast<char32_t>(wide[index]);
        if constexpr (sizeof(wchar_t) == 2) {
            if (code >= 0xD800 && code <= 0xDBFF && index + 1 < wide.size()) {
                const char32_t low = static_cast<char32_t>(wide[index + 1]);
                if (low >= 0xDC00 && low <= 0xDFFF) {
                    code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                    ++index;
                }
            }
        }
        append_utf8(utf8, code);
    }
    return utf8;
}

#endif

std::string normalize_separators(std::string_view path) {
    std::string normalized(path);
    for (char& value : normalized) {
        if (value == '\\') {
            value = '/';
        }
    }
    return normalized;
}

bool is_absolute(std::string_view path) {
    if (path.empty()) {
        return false;
    }
    if (is_separator(path.front())) {
        return true;
    }
    return path.size() >= 3 && is_ascii_letter(path[0]) && path[1] == ':' && is_separator(path[2]);
}

std::optional<char> drive_letter(std::string_view path) {
    if (path.size() >= 2 && is_ascii_letter(path[0]) && path[1] == ':') {
        const char letter = path[0];
        return static_cast<char>(letter >= 'a' && letter <= 'z' ? letter - 'a' + 'A' : letter);
    }
    return std::nullopt;
}

RelativePathKind classify_relative_path(std::string_view path) {
    if (path.empty()) {
        return RelativePathKind::kEmpty;
    }

    // A single trailing separator marks a directory entry ("dir/"), not an
    // empty segment.
    if (path.size() > 1 && is_separator(path.back())) {
        path.remove_suffix(1);
    }
    if (path.empty()) {
        return RelativePathKind::kAbsolute;
    }

    if (is_separator(path.front())) {
        if (path.size() >= 2 && is_separator(path[1])) {
            return RelativePathKind::kUnc;
        }
        return RelativePathKind::kAbsolute;
    }
    if (path.size() >= 2 && is_ascii_letter(path[0]) && path[1] == ':') {
        return RelativePathKind::kDrive;
    }

    std::size_t start = 0;
    while (start <= path.size()) {
        std::size_t end = start;
        while (end < path.size() && !is_separator(path[end])) {
            ++end;
        }
        const std::string_view segment = path.substr(start, end - start);
        if (segment.empty()) {
            return RelativePathKind::kEmpty;
        }
        if (segment == "..") {
            return RelativePathKind::kDotdot;
        }
        if (is_reserved_name(segment)) {
            return RelativePathKind::kReserved;
        }
        if (segment.back() == '.') {
            return RelativePathKind::kTrailingDot;
        }
        if (segment.back() == ' ') {
            return RelativePathKind::kTrailingSpace;
        }
        if (has_invalid_char(segment)) {
            return RelativePathKind::kInvalidChar;
        }
        if (end == path.size()) {
            break;
        }
        start = end + 1;
    }
    return RelativePathKind::kOk;
}

std::wstring to_long_path(std::wstring_view path) {
#ifdef _WIN32
    if (path.size() < kMaxPathLength) {
        return std::wstring(path);
    }
    std::wstring normalized(path);
    for (wchar_t& value : normalized) {
        if (value == L'/') {
            value = L'\\';
        }
    }
    if (normalized.rfind(L"\\\\?\\", 0) == 0) {
        return normalized;
    }
    const bool unc = normalized.size() >= 2 && normalized[0] == L'\\' && normalized[1] == L'\\';
    const bool drive = normalized.size() >= 3 && is_ascii_letter(static_cast<char>(normalized[0])) &&
                       normalized[1] == L':' && normalized[2] == L'\\';
    if (unc) {
        return L"\\\\?\\UNC\\" + normalized.substr(2);
    }
    if (drive) {
        return L"\\\\?\\" + normalized;
    }
    return std::wstring(path);
#else
    return std::wstring(path);
#endif
}

}  // namespace digamma::fs
