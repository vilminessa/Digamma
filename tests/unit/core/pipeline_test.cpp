// Tests for the parallel block pipelines: the writer (compression pool +
// ordered commit) and the extractor (decode pool + LRU block cache).
//
// Determinism is checked byte for byte: two archives created with different
// thread counts must be identical. The scaling numbers are measured and
// printed, not asserted (timing assertions are flaky on shared machines).

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <vector>

#include "digamma/core/archive.hpp"
#include "digamma/format/constants.hpp"
#include "test.hpp"

namespace {

class TempDir {
public:
    TempDir() {
        static std::atomic<std::uint64_t> counter{0};
        const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("dgm-pipeline-" + std::to_string(ticks) + "-" +
                 std::to_string(counter.fetch_add(1)));
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

void write_text(const std::filesystem::path& path, const std::string& text) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(text.data(), static_cast<std::streamsize>(text.size()));
}

std::string read_text(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

// Deterministic, compressible-enough content with mixed runs.
std::string make_payload(std::size_t size, unsigned seed) {
    std::string text;
    text.reserve(size);
    std::uint32_t state = seed;
    const std::string pattern = "Digamma block pipeline: 0123456789abcdef\n";
    while (text.size() < size) {
        state = state * 1664525u + 1013904223u;
        if ((state >> 28) < 6) {
            text.append(pattern);
        } else {
            text.push_back(static_cast<char>('a' + (state >> 24) % 26));
        }
    }
    text.resize(size);
    return text;
}

// Builds a source tree with a few files and returns the item to archive.
std::filesystem::path build_source(const std::filesystem::path& root) {
    const std::filesystem::path source = root / "src";
    write_text(source / "a.txt", make_payload(700 * 1024, 1));
    write_text(source / "sub" / "b.txt", make_payload(500 * 1024, 2));
    write_text(source / "sub" / "c.txt", make_payload(320 * 1024, 3));
    return source;
}

std::vector<std::byte> read_bytes(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    const std::vector<char> chars{std::istreambuf_iterator<char>(stream),
                                 std::istreambuf_iterator<char>()};
    std::vector<std::byte> bytes(chars.size());
    std::transform(chars.begin(), chars.end(), bytes.begin(),
                   [](char value) { return static_cast<std::byte>(value); });
    return bytes;
}

void require_same_tree(const std::filesystem::path& left, const std::filesystem::path& right) {
    for (const std::filesystem::directory_entry& entry :
         std::filesystem::recursive_directory_iterator(left)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const std::filesystem::path relative = std::filesystem::relative(entry.path(), left);
        const std::filesystem::path other = right / relative;
        REQUIRE(std::filesystem::exists(other));
        REQUIRE_EQ(read_text(entry.path()), read_text(other));
    }
}

double milliseconds_since(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
        .count();
}

// First byte where the two buffers differ (npos when they are equal).
std::size_t first_difference(const std::vector<std::byte>& left,
                             const std::vector<std::byte>& right) {
    const std::size_t common = std::min(left.size(), right.size());
    for (std::size_t index = 0; index < common; ++index) {
        if (left[index] != right[index]) {
            return index;
        }
    }
    return left.size() == right.size() ? std::string::npos : common;
}

// Pins the timestamps of a freshly written tree. NTFS updates directory
// mtimes asynchronously after entries are created, so two walks milliseconds
// apart could otherwise see different values and make a byte comparison fail
// for reasons unrelated to the pipeline.
void pin_mtimes(const std::filesystem::path& root) {
    const std::filesystem::file_time_type fixed =
        std::filesystem::file_time_type::clock::now() - std::chrono::hours(1);
    std::vector<std::filesystem::path> directories;
    for (const std::filesystem::directory_entry& entry :
         std::filesystem::recursive_directory_iterator(root)) {
        if (entry.is_directory()) {
            directories.push_back(entry.path());
        } else {
            std::filesystem::last_write_time(entry.path(), fixed);
        }
    }
    for (auto item = directories.rbegin(); item != directories.rend(); ++item) {
        std::filesystem::last_write_time(*item, fixed);
    }
    std::filesystem::last_write_time(root, fixed);
}

}  // namespace

TEST(writer_is_deterministic_across_thread_counts) {
    TempDir temp;
    const std::filesystem::path source = build_source(temp.path());
    pin_mtimes(source);
    const std::array<std::filesystem::path, 1> items{source};

    digamma::core::AddOptions one;
    one.block_size = 256u * 1024u;  // force several blocks
    one.threads = 1;
    one.created_ns = 1'234'567'890;  // fixed META timestamp: byte-identical runs
    digamma::core::AddOptions many = one;
    many.threads = 16;

    const std::filesystem::path single = temp.path() / "single.v6";
    const std::filesystem::path parallel = temp.path() / "parallel.v6";
    REQUIRE(digamma::core::create_archive(single, items, one).ok());
    REQUIRE(digamma::core::create_archive(parallel, items, many).ok());

    const std::vector<std::byte> single_bytes = read_bytes(single);
    const std::vector<std::byte> parallel_bytes = read_bytes(parallel);
    REQUIRE(!single_bytes.empty());
    const std::size_t first = first_difference(single_bytes, parallel_bytes);
    if (first != std::string::npos) {
        std::printf("[ INFO ] deterministic archives differ first at byte %zu of %zu\n", first,
                    single_bytes.size());
    }
    REQUIRE(single_bytes == parallel_bytes);

    const digamma::core::Result<digamma::core::ArchiveInfo> info =
        digamma::core::inspect_archive(single);
    REQUIRE(info.ok());
    REQUIRE(info.value().block_count > 1);
    REQUIRE(info.value().solid);
    REQUIRE_EQ(info.value().default_block_size, std::uint32_t{256u * 1024u});
    REQUIRE(std::any_of(info.value().codecs.begin(), info.value().codecs.end(),
                        [](const digamma::core::CodecSummary& codec) {
                            // DGLZ2 (0x11) is the default write codec.
                            return codec.codec_id == digamma::format::kCodecDglz2;
                        }));
}

TEST(writer_parallel_extract_matches_sequential) {
    TempDir temp;
    const std::filesystem::path source = build_source(temp.path());
    const std::array<std::filesystem::path, 1> items{source};

    digamma::core::AddOptions add;
    add.block_size = 256u * 1024u;
    const std::filesystem::path archive = temp.path() / "a.v6";
    REQUIRE(digamma::core::create_archive(archive, items, add).ok());

    digamma::core::ExtractOptions sequential;
    sequential.out_dir = temp.path() / "out1";
    REQUIRE(digamma::core::extract_archive(archive, sequential).ok());

    digamma::core::ExtractOptions parallel;
    parallel.out_dir = temp.path() / "out4";
    parallel.threads = 4;
    std::vector<std::uint64_t> block_events;
    parallel.progress = [&](const digamma::core::ProgressEvent& event) {
        if (event.phase == digamma::core::ProgressPhase::kExtract) {
            block_events.push_back(event.block_index);
        }
    };
    REQUIRE(digamma::core::extract_archive(archive, parallel).ok());
    require_same_tree(sequential.out_dir, parallel.out_dir);

    // Ordered progress: block indexes never move backwards.
    REQUIRE(!block_events.empty());
    REQUIRE(std::is_sorted(block_events.begin(), block_events.end()));
}

TEST(block_alignment_option_controls_layout) {
    TempDir temp;
    const std::filesystem::path source = build_source(temp.path());
    const std::array<std::filesystem::path, 1> items{source};

    digamma::core::AddOptions add;
    add.block_size = 256u * 1024u;
    add.created_ns = 42;
    add.block_alignment = 512;
    const std::filesystem::path small = temp.path() / "a512.v6";
    REQUIRE(digamma::core::create_archive(small, items, add).ok());

    const digamma::core::Result<digamma::core::ArchiveInfo> info =
        digamma::core::inspect_archive(small);
    REQUIRE(info.ok());
    REQUIRE_EQ(info.value().block_alignment, std::uint32_t{512});

    // The reader derives the alignment from the header: test and extract work.
    REQUIRE(digamma::core::test_archive(small).ok());
    digamma::core::ExtractOptions extract;
    extract.out_dir = temp.path() / "out";
    REQUIRE(digamma::core::extract_archive(small, extract).ok());
    require_same_tree(source, extract.out_dir / source.filename());

    // Less alignment means less padding: the same input packs smaller.
    add.block_alignment = 4096;
    const std::filesystem::path big = temp.path() / "a4096.v6";
    REQUIRE(digamma::core::create_archive(big, items, add).ok());
    REQUIRE(std::filesystem::file_size(small) < std::filesystem::file_size(big));

    // Only the alignments the format allows are accepted.
    add.block_alignment = 1024;
    const digamma::core::Result<void> rejected =
        digamma::core::create_archive(temp.path() / "bad.v6", items, add);
    REQUIRE(!rejected.ok());
    REQUIRE_EQ(rejected.error(), digamma::core::CoreError::kInvalidArgument);
}

TEST(parallel_extract_cancels) {
    TempDir temp;
    const std::filesystem::path source = build_source(temp.path());
    const std::array<std::filesystem::path, 1> items{source};
    const std::filesystem::path archive = temp.path() / "a.v6";
    digamma::core::AddOptions add;
    add.block_size = 256u * 1024u;  // several blocks: a cancel after block 1
    REQUIRE(digamma::core::create_archive(archive, items, add).ok());

    std::atomic_bool cancel{false};
    bool cancelled_after_block = false;
    digamma::core::ExtractOptions options;
    options.out_dir = temp.path() / "out";
    options.threads = 4;
    options.cancel = &cancel;
    options.progress = [&](const digamma::core::ProgressEvent& event) {
        if (event.phase != digamma::core::ProgressPhase::kExtract) {
            return;
        }
        if (event.block_index >= 1) {
            cancel.store(true);
            cancelled_after_block = true;
        }
    };
    const digamma::core::Result<void> result = digamma::core::extract_archive(archive, options);
    REQUIRE(cancelled_after_block);
    REQUIRE(!result.ok());
    REQUIRE_EQ(result.error(), digamma::core::CoreError::kInterrupted);
}

TEST(writer_scaling_measurement) {
    TempDir temp;
    const std::filesystem::path source = build_source(temp.path());
    const std::array<std::filesystem::path, 1> items{source};

    const auto measure = [&](int threads, const char* name) {
        digamma::core::AddOptions options;
        options.block_size = 256u * 1024u;
        options.threads = threads;
        options.created_ns = 42;
        const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        REQUIRE(digamma::core::create_archive(temp.path() / (std::string(name) + ".v6"), items,
                                              options)
                    .ok());
        return milliseconds_since(start);
    };

    const double single = measure(1, "scale1");
    const double many = measure(4, "scale4");
    // Informational only: no timing assertion on a shared machine.
    std::printf("[ INFO ] scaling: 1 thread %.1f ms, 4 threads %.1f ms (%.2fx)\n", single, many,
                many > 0.0 ? single / many : 0.0);
}
