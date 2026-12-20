// Extraction policy tests: unsafe paths, overwrite, include/exclude filters.

#include <array>
#include <atomic>
#include <cstddef>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "digamma/core/reader.hpp"
#include "digamma/core/writer.hpp"
#include "digamma/format/toc.hpp"
#include "digamma/format/writer.hpp"
#include "test.hpp"
#include "test_util.hpp"

using namespace digamma::core;
using namespace roundtrip_test;

namespace {

// Builds a minimal valid archive (no blocks) whose TOC contains the given
// root-level file names. The names pass the format's NAME validation but may be
// unsafe for extraction.
void write_toc_archive(const std::filesystem::path& archive,
                       std::initializer_list<std::string_view> names) {
    digamma::format::Toc toc;
    for (const std::string_view name : names) {
        digamma::format::TocEntry entry;
        entry.type = digamma::format::EntryType::kFile;
        entry.name = bytes_of(name);
        entry.size = 0;
        entry.extents = std::vector<digamma::format::Extent>{};
        toc.entries.push_back(std::move(entry));
    }
    const digamma::format::Result<std::vector<std::byte>> bytes =
        digamma::format::build_archive_no_blocks(toc);
    REQUIRE(bytes.ok());
    write_file(archive, bytes.value());
}

}  // namespace

TEST(unsafe_paths_are_refused) {
    // "..\evil.txt" is a single legal NAME (only '/' is forbidden inside a
    // NAME) that classify_relative_path sees as a '..' segment. "CON" is a
    // reserved device name, "C:evil.txt" a drive-relative path.
    const std::array<std::string_view, 3> names{"..\\evil.txt", "CON", "C:evil.txt"};
    for (const std::string_view name : names) {
        TempTree tree;
        const std::filesystem::path archive = tree.root() / "unsafe.v6";
        write_toc_archive(archive, {name});

        ExtractOptions options;
        options.out_dir = tree.root() / "out";
        const Result<void> extracted = extract_archive(archive, options);
        REQUIRE(!extracted.ok());
        REQUIRE_EQ(extracted.error(), CoreError::kUnsafePath);

        REQUIRE(!std::filesystem::exists(tree.root() / "evil.txt"));
        if (std::filesystem::exists(options.out_dir)) {
            REQUIRE(std::filesystem::is_empty(options.out_dir));
        }
    }
}

TEST(overwrite_policy) {
    TempTree tree;
    tree.write_text("src/f.txt", "one");
    const std::filesystem::path source = tree.root() / "src";
    const std::filesystem::path archive = tree.root() / "a.v6";
    const std::array<std::filesystem::path, 1> items{source};
    REQUIRE(create_archive(archive, items, AddOptions{}).ok());

    ExtractOptions options;
    options.out_dir = tree.root() / "out";
    REQUIRE(extract_archive(archive, options).ok());
    const std::filesystem::path target = options.out_dir / "src" / "f.txt";
    REQUIRE(read_file(target) == bytes_of("one"));

    write_file(target, bytes_of("changed"));
    options.overwrite = OverwriteMode::kNone;
    const Result<void> second = extract_archive(archive, options);
    REQUIRE(!second.ok());
    REQUIRE_EQ(second.error(), CoreError::kExists);
    REQUIRE(read_file(target) == bytes_of("changed"));  // untouched

    options.overwrite = OverwriteMode::kAll;
    REQUIRE(extract_archive(archive, options).ok());
    REQUIRE(read_file(target) == bytes_of("one"));
}

TEST(include_exclude_filters) {
    TempTree tree;
    tree.write_text("data/a.txt", "a");
    tree.write_text("data/b.bin", "b");
    tree.write_text("data/sub/c.txt", "c");
    tree.write_text("data/sub/d.log", "d");
    const std::filesystem::path source = tree.root() / "data";
    const std::filesystem::path archive = tree.root() / "a.v6";
    const std::array<std::filesystem::path, 1> items{source};
    REQUIRE(create_archive(archive, items, AddOptions{}).ok());

    {
        ExtractOptions options;
        options.out_dir = tree.root() / "inc";
        options.includes = {"**/*.txt"};
        REQUIRE(extract_archive(archive, options).ok());
        REQUIRE(std::filesystem::exists(options.out_dir / "data/a.txt"));
        REQUIRE(std::filesystem::exists(options.out_dir / "data/sub/c.txt"));
        REQUIRE(!std::filesystem::exists(options.out_dir / "data/b.bin"));
        REQUIRE(!std::filesystem::exists(options.out_dir / "data/sub/d.log"));
    }
    {
        ExtractOptions options;
        options.out_dir = tree.root() / "exc";
        options.excludes = {"data/sub/**"};
        REQUIRE(extract_archive(archive, options).ok());
        REQUIRE(std::filesystem::exists(options.out_dir / "data/a.txt"));
        REQUIRE(std::filesystem::exists(options.out_dir / "data/b.bin"));
        REQUIRE(!std::filesystem::exists(options.out_dir / "data/sub/c.txt"));
    }
    {
        // Exclude wins over include.
        ExtractOptions options;
        options.out_dir = tree.root() / "pri";
        options.includes = {"**/*.txt"};
        options.excludes = {"data/sub/*"};
        REQUIRE(extract_archive(archive, options).ok());
        REQUIRE(std::filesystem::exists(options.out_dir / "data/a.txt"));
        REQUIRE(!std::filesystem::exists(options.out_dir / "data/sub/c.txt"));
    }
}

TEST(overwrite_modes) {
    TempTree tree;
    tree.write_text("src/f.txt", "new");
    const std::filesystem::path source = tree.root() / "src";
    const std::filesystem::path archive = tree.root() / "a.v6";
    const std::array<std::filesystem::path, 1> items{source};
    REQUIRE(create_archive(archive, items, AddOptions{}).ok());

    const auto prepare = [&](std::string_view name) {
        const std::filesystem::path out = tree.root() / name;
        std::filesystem::create_directories(out / "src");
        write_file(out / "src" / "f.txt", bytes_of("old"));
        return out;
    };

    {
        ExtractOptions options;
        options.out_dir = prepare("none");
        const Result<void> result = extract_archive(archive, options);
        REQUIRE(!result.ok());
        REQUIRE_EQ(result.error(), CoreError::kExists);
        REQUIRE(read_file(options.out_dir / "src" / "f.txt") == bytes_of("old"));
    }
    {
        ExtractOptions options;
        options.out_dir = prepare("skip");
        options.overwrite = OverwriteMode::kSkip;
        const Result<void> result = extract_archive(archive, options);
        REQUIRE(result.ok());
        REQUIRE(!result.status().message().empty());
        REQUIRE(read_file(options.out_dir / "src" / "f.txt") == bytes_of("old"));
    }
    {
        ExtractOptions options;
        options.out_dir = prepare("all");
        options.overwrite = OverwriteMode::kAll;
        REQUIRE(extract_archive(archive, options).ok());
        REQUIRE(read_file(options.out_dir / "src" / "f.txt") == bytes_of("new"));
    }
    {
        ExtractOptions options;
        options.out_dir = prepare("rename");
        options.overwrite = OverwriteMode::kRename;
        REQUIRE(extract_archive(archive, options).ok());
        REQUIRE(read_file(options.out_dir / "src" / "f.txt") == bytes_of("old"));
        REQUIRE(read_file(options.out_dir / "src" / "f (1).txt") == bytes_of("new"));
    }
    {
        ExtractOptions options;
        options.out_dir = prepare("rename-new");
        options.overwrite = OverwriteMode::kRenameNew;
        REQUIRE(extract_archive(archive, options).ok());
        REQUIRE(read_file(options.out_dir / "src" / "f.txt") == bytes_of("new"));
        REQUIRE(read_file(options.out_dir / "src" / "f (1).txt") == bytes_of("old"));
    }
}

TEST(strip_paths_flat_extract) {
    TempTree tree;
    tree.write_text("data/a.txt", "A1");
    tree.write_text("data/other/a.txt", "A2");
    tree.write_text("data/other/b.txt", "B");
    const std::filesystem::path source = tree.root() / "data";
    const std::filesystem::path archive = tree.root() / "a.v6";
    const std::array<std::filesystem::path, 1> items{source};
    REQUIRE(create_archive(archive, items, AddOptions{}).ok());

    {
        // Two "a.txt" entries: the second one collides and the default policy stops.
        // Entries are visited directories-first, so other/a.txt is extracted first.
        ExtractOptions options;
        options.out_dir = tree.root() / "flat-none";
        options.strip_paths = true;
        const Result<void> result = extract_archive(archive, options);
        REQUIRE(!result.ok());
        REQUIRE_EQ(result.error(), CoreError::kExists);
        REQUIRE(read_file(options.out_dir / "a.txt") == bytes_of("A2"));
    }
    {
        ExtractOptions options;
        options.out_dir = tree.root() / "flat-rename";
        options.strip_paths = true;
        options.overwrite = OverwriteMode::kRename;
        REQUIRE(extract_archive(archive, options).ok());
        REQUIRE(read_file(options.out_dir / "a.txt") == bytes_of("A2"));
        REQUIRE(read_file(options.out_dir / "a (1).txt") == bytes_of("A1"));
        REQUIRE(read_file(options.out_dir / "b.txt") == bytes_of("B"));
    }
    {
        ExtractOptions options;
        options.out_dir = tree.root() / "flat-skip";
        options.strip_paths = true;
        options.overwrite = OverwriteMode::kSkip;
        const Result<void> result = extract_archive(archive, options);
        REQUIRE(result.ok());
        REQUIRE(!result.status().message().empty());
        REQUIRE(read_file(options.out_dir / "a.txt") == bytes_of("A2"));
        REQUIRE(read_file(options.out_dir / "b.txt") == bytes_of("B"));
    }
}

TEST(cancellation_extract) {
    TempTree tree;
    tree.write_bytes("big.bin", random_bytes(1024 * 1024, 3));
    const std::filesystem::path file = tree.root() / "big.bin";
    const std::filesystem::path archive = tree.root() / "cancel-extract.v6";
    AddOptions add_options;
    add_options.block_size = 256u * 1024u;
    const std::array<std::filesystem::path, 1> items{file};
    REQUIRE(create_archive(archive, items, add_options).ok());

    std::atomic_bool cancel{false};
    std::size_t events = 0;
    ExtractOptions options;
    options.out_dir = tree.root() / "out";
    options.progress = [&](const ProgressEvent&) {
        ++events;
        cancel = true;
    };
    options.cancel = &cancel;
    const Result<void> extracted = extract_archive(archive, options);
    REQUIRE(!extracted.ok());
    REQUIRE_EQ(extracted.error(), CoreError::kInterrupted);
    REQUIRE_EQ(events, std::size_t{1});

    // No partial file survived: only complete, renamed files may exist.
    for (const std::filesystem::directory_entry& item :
         std::filesystem::recursive_directory_iterator(options.out_dir)) {
        REQUIRE(!item.is_regular_file());
    }
}
