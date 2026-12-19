#include <string>

#include "digamma/fs/path.hpp"
#include "test.hpp"

using digamma::fs::RelativePathKind;
using digamma::fs::classify_relative_path;
using digamma::fs::drive_letter;
using digamma::fs::is_absolute;
using digamma::fs::normalize_separators;
using digamma::fs::to_long_path;
using digamma::fs::utf8_to_wide;
using digamma::fs::wide_to_utf8;

TEST(classify_safe_paths) {
    REQUIRE_EQ(classify_relative_path("dir/file.txt"), RelativePathKind::kOk);
    REQUIRE_EQ(classify_relative_path("a/b/c.dat"), RelativePathKind::kOk);
    REQUIRE_EQ(classify_relative_path("dir/"), RelativePathKind::kOk);
    REQUIRE_EQ(classify_relative_path("Привет/файл.txt"), RelativePathKind::kOk);
    REQUIRE_EQ(classify_relative_path("file.name.with.dots"), RelativePathKind::kOk);
}

TEST(classify_rejects_traversal) {
    REQUIRE_EQ(classify_relative_path("../evil.txt"), RelativePathKind::kDotdot);
    REQUIRE_EQ(classify_relative_path("dir/../evil.txt"), RelativePathKind::kDotdot);
    REQUIRE_EQ(classify_relative_path("dir\\..\\evil.txt"), RelativePathKind::kDotdot);
}

TEST(classify_rejects_absolute_and_drive) {
    REQUIRE_EQ(classify_relative_path("/etc/passwd"), RelativePathKind::kAbsolute);
    REQUIRE_EQ(classify_relative_path("\\evil.txt"), RelativePathKind::kAbsolute);
    REQUIRE_EQ(classify_relative_path("//server/share/x"), RelativePathKind::kUnc);
    REQUIRE_EQ(classify_relative_path("\\\\server\\share\\x"), RelativePathKind::kUnc);
    REQUIRE_EQ(classify_relative_path("C:\\Windows\\x"), RelativePathKind::kDrive);
    REQUIRE_EQ(classify_relative_path("c:file.txt"), RelativePathKind::kDrive);
}

TEST(classify_rejects_reserved_names) {
    for (const char* name : {"CON", "CON.txt", "con.tar", "NUL", "nul.dat", "COM1", "lpt9.log", "dir/AUX.dat",
                             "PRN"}) {
        REQUIRE_EQ(classify_relative_path(name), RelativePathKind::kReserved);
    }
}

TEST(classify_rejects_trailing_dot_and_space) {
    REQUIRE_EQ(classify_relative_path("file."), RelativePathKind::kTrailingDot);
    REQUIRE_EQ(classify_relative_path("dir./file.txt"), RelativePathKind::kTrailingDot);
    REQUIRE_EQ(classify_relative_path("."), RelativePathKind::kTrailingDot);
    REQUIRE_EQ(classify_relative_path("file "), RelativePathKind::kTrailingSpace);
    REQUIRE_EQ(classify_relative_path("dir /file.txt"), RelativePathKind::kTrailingSpace);
}

TEST(classify_rejects_empty_segments) {
    REQUIRE_EQ(classify_relative_path(""), RelativePathKind::kEmpty);
    REQUIRE_EQ(classify_relative_path("a//b"), RelativePathKind::kEmpty);
    REQUIRE_EQ(classify_relative_path("a\\\\b"), RelativePathKind::kEmpty);
}

TEST(classify_rejects_invalid_characters) {
    REQUIRE_EQ(classify_relative_path("stream.txt:hidden"), RelativePathKind::kInvalidChar);
    REQUIRE_EQ(classify_relative_path("bad<name"), RelativePathKind::kInvalidChar);
}

TEST(utf8_wide_roundtrip) {
    const std::string samples[] = {
        "plain.txt",
        "Привет, мир/файл.txt",
        "日本語/テスト",
        "emoji \xF0\x9F\x98\x80",
    };
    for (const std::string& sample : samples) {
        const std::wstring wide = utf8_to_wide(sample);
        REQUIRE(!wide.empty());
        REQUIRE_EQ(wide_to_utf8(wide), sample);
    }
    REQUIRE(utf8_to_wide("").empty());
    REQUIRE(wide_to_utf8(L"").empty());
}

TEST(path_normalization_and_shape) {
    REQUIRE_EQ(normalize_separators("C:\\Users\\x\\a.txt"), std::string("C:/Users/x/a.txt"));
    REQUIRE_EQ(normalize_separators("a/b"), std::string("a/b"));

    REQUIRE(is_absolute("C:/x"));
    REQUIRE(is_absolute("C:\\x"));
    REQUIRE(is_absolute("/x"));
    REQUIRE(is_absolute("\\\\server\\share"));
    REQUIRE(!is_absolute("x/y"));
    REQUIRE(!is_absolute("C:x"));
    REQUIRE(!is_absolute(""));

    REQUIRE_EQ(drive_letter("C:\\x").value(), 'C');
    REQUIRE_EQ(drive_letter("d:/x").value(), 'D');
    REQUIRE(!drive_letter("x").has_value());
    REQUIRE(!drive_letter("").has_value());
}

TEST(long_path_prefix) {
#ifdef _WIN32
    REQUIRE_EQ(to_long_path(L"C:\\short\\file.txt"), std::wstring(L"C:\\short\\file.txt"));

    std::wstring long_path = L"C:\\";
    while (long_path.size() < 300) {
        long_path += L"segment\\";
    }
    long_path += L"file.txt";
    const std::wstring prefixed = to_long_path(long_path);
    REQUIRE(prefixed.starts_with(L"\\\\?\\C:\\"));

    std::wstring unc = L"\\\\server\\share\\";
    while (unc.size() < 300) {
        unc += L"dir\\";
    }
    REQUIRE(to_long_path(unc).starts_with(L"\\\\?\\UNC\\server\\share\\"));

    const std::wstring relative(300, L'a');
    REQUIRE_EQ(to_long_path(relative), relative);
#else
    const std::wstring path(300, L'a');
    REQUIRE_EQ(to_long_path(path), path);
#endif
}
