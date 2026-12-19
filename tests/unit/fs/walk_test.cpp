#include <filesystem>
#include <string>
#include <string_view>

#include "digamma/fs/walk.hpp"
#include "temp_dir.hpp"
#include "test.hpp"

using digamma::fs::DirEntry;
using digamma::fs::WalkResult;
using digamma::fs::expand_wildcards;
using digamma::fs::walk_directory;
using digamma::fs::wildcard_match;
using digamma::test::TempDir;
using digamma::test::write_text_file;

namespace {

const DirEntry* find_entry(const WalkResult& result, std::string_view suffix) {
    for (const DirEntry& entry : result.entries) {
        if (entry.path.ends_with(suffix)) {
            return &entry;
        }
    }
    return nullptr;
}

// Creates a.txt (3 bytes), b.cpp (5 bytes) and sub/c.cpp (4 bytes).
void populate(const TempDir& dir) {
    write_text_file(dir.path() / "a.txt", "abc");
    write_text_file(dir.path() / "b.cpp", "hello");
    std::filesystem::create_directory(dir.path() / "sub");
    write_text_file(dir.path() / "sub" / "c.cpp", "four");
}

}  // namespace

TEST(walk_non_recursive) {
    TempDir dir;
    populate(dir);

    const WalkResult result = walk_directory(dir.utf8(), false);
    REQUIRE(result.errors.empty());
    REQUIRE_EQ(result.entries.size(), std::size_t{3});

    const DirEntry* file = find_entry(result, "/a.txt");
    REQUIRE(file != nullptr);
    REQUIRE(!file->is_dir);
    REQUIRE(!file->is_symlink);
    REQUIRE_EQ(file->size, std::uint64_t{3});
    REQUIRE(file->mtime_ns > 0);

    const DirEntry* sub = find_entry(result, "/sub");
    REQUIRE(sub != nullptr);
    REQUIRE(sub->is_dir);

    REQUIRE(find_entry(result, "/c.cpp") == nullptr);
}

TEST(walk_recursive) {
    TempDir dir;
    populate(dir);

    const WalkResult result = walk_directory(dir.utf8(), true);
    REQUIRE(result.errors.empty());
    REQUIRE_EQ(result.entries.size(), std::size_t{4});

    const DirEntry* nested = find_entry(result, "/sub/c.cpp");
    REQUIRE(nested != nullptr);
    REQUIRE(!nested->is_dir);
    REQUIRE_EQ(nested->size, std::uint64_t{4});
    REQUIRE(nested->mtime_ns > 0);
}

TEST(walk_missing_directory_reports_error) {
    TempDir dir;
    const WalkResult result = walk_directory(dir.utf8() + "/missing", false);
    REQUIRE(result.entries.empty());
    REQUIRE_EQ(result.errors.size(), std::size_t{1});
    REQUIRE(!result.errors.front().status.ok());
}

TEST(wildcard_matching) {
    REQUIRE(wildcard_match("*.txt", "a.txt", true));
    REQUIRE(!wildcard_match("*.txt", "a.bin", true));
    REQUIRE(!wildcard_match("*.txt", "dir/a.txt", true));

    REQUIRE(wildcard_match("**/*.txt", "a.txt", true));
    REQUIRE(wildcard_match("**/*.txt", "dir/a.txt", true));
    REQUIRE(wildcard_match("**/*.txt", "dir/deep/a.txt", true));

    REQUIRE(wildcard_match("a?.bin", "a1.bin", true));
    REQUIRE(!wildcard_match("a?.bin", "a12.bin", true));
    REQUIRE(!wildcard_match("a?.bin", "a/.bin", true));

    REQUIRE(wildcard_match("src/**/x.cpp", "src/x.cpp", true));
    REQUIRE(wildcard_match("src/**/x.cpp", "src/a/b/x.cpp", true));

    REQUIRE(wildcard_match("*.TXT", "a.txt", true));
    REQUIRE(!wildcard_match("*.TXT", "a.txt", false));
#ifdef _WIN32
    // Windows defaults to case-insensitive matching.
    REQUIRE(wildcard_match("*.TXT", "a.txt"));
    REQUIRE(wildcard_match("*.txt", "A.TXT"));
#endif
}

TEST(expand_wildcards_on_disk) {
    TempDir dir;
    populate(dir);

    const auto txt = expand_wildcards(dir.utf8() + "/*.txt", true);
    REQUIRE_EQ(txt.size(), std::size_t{1});
    REQUIRE(txt.front().ends_with("/a.txt"));

    const auto all_txt = expand_wildcards(dir.utf8() + "/**/*.txt", true);
    REQUIRE_EQ(all_txt.size(), std::size_t{1});

    const auto cpp = expand_wildcards(dir.utf8() + "/**/*.cpp", true);
    REQUIRE_EQ(cpp.size(), std::size_t{2});
    REQUIRE(cpp[0].ends_with("/b.cpp"));
    REQUIRE(cpp[1].ends_with("/sub/c.cpp"));

    const auto none = expand_wildcards(dir.utf8() + "/*.zip", true);
    REQUIRE(none.empty());
}
