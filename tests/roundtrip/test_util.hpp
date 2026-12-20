#pragma once

// Helpers shared by the round-trip tests: an RAII temporary tree, deterministic
// data generators, tree comparison and archive inspection through the format
// layer (format::ArchiveReader refuses DGLZ blocks by design, so tests that
// need the block index use the lower-level format primitives).

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "digamma/format/block.hpp"
#include "digamma/format/chunk.hpp"
#include "digamma/format/constants.hpp"
#include "digamma/format/file_header.hpp"
#include "digamma/format/footer.hpp"
#include "digamma/format/toc.hpp"
#include "digamma/fs/path.hpp"
#include "test.hpp"

namespace roundtrip_test {

inline std::filesystem::path u8path(std::string_view utf8) {
#ifdef _WIN32
    return std::filesystem::path(digamma::fs::utf8_to_wide(utf8));
#else
    return std::filesystem::path(std::string(utf8));
#endif
}

inline std::string path_u8(const std::filesystem::path& path) {
#ifdef _WIN32
    return digamma::fs::wide_to_utf8(path.native());
#else
    return path.native();
#endif
}

// Unique directory under the system temp directory, removed on destruction.
class TempTree {
public:
    TempTree() {
        static std::atomic<unsigned> counter{0};
        std::random_device random;
        const std::filesystem::path base = std::filesystem::temp_directory_path();
        for (;;) {
            const std::filesystem::path candidate =
                base / ("digamma_roundtrip_" + std::to_string(random()) + '_' +
                        std::to_string(counter.fetch_add(1)));
            std::error_code error;
            if (std::filesystem::create_directory(candidate, error)) {
                root_ = candidate;
                break;
            }
        }
    }

    ~TempTree() {
        std::error_code error;
        std::filesystem::remove_all(root_, error);
    }

    TempTree(const TempTree&) = delete;
    TempTree& operator=(const TempTree&) = delete;

    const std::filesystem::path& root() const { return root_; }

    std::filesystem::path make_dirs(std::string_view relative) {
        const std::filesystem::path path = root_ / u8path(relative);
        std::filesystem::create_directories(path);
        return path;
    }

    std::filesystem::path write_bytes(std::string_view relative, std::span<const std::byte> data) {
        const std::filesystem::path path = root_ / u8path(relative);
        std::filesystem::create_directories(path.parent_path());
        std::ofstream stream(path, std::ios::binary | std::ios::trunc);
        if (!data.empty()) {
            stream.write(reinterpret_cast<const char*>(data.data()),
                         static_cast<std::streamsize>(data.size()));
        }
        REQUIRE(static_cast<bool>(stream));
        return path;
    }

    std::filesystem::path write_text(std::string_view relative, std::string_view text) {
        return write_bytes(relative,
                           std::span<const std::byte>(reinterpret_cast<const std::byte*>(text.data()),
                                                      text.size()));
    }

private:
    std::filesystem::path root_;
};

inline std::vector<std::byte> read_file(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    REQUIRE(static_cast<bool>(stream));
    const std::streamoff size = stream.tellg();
    REQUIRE(size >= 0);
    std::vector<std::byte> data(static_cast<std::size_t>(size));
    stream.seekg(0, std::ios::beg);
    if (!data.empty()) {
        stream.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
        REQUIRE(static_cast<bool>(stream));
    }
    return data;
}

inline void write_file(const std::filesystem::path& path, std::span<const std::byte> data) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!data.empty()) {
        stream.write(reinterpret_cast<const char*>(data.data()),
                     static_cast<std::streamsize>(data.size()));
    }
    REQUIRE(static_cast<bool>(stream));
}

inline std::vector<std::byte> random_bytes(std::size_t count, std::uint32_t seed) {
    std::mt19937 engine(seed);
    std::uniform_int_distribution<unsigned> distribution(0, 255);
    std::vector<std::byte> data(count);
    for (std::byte& byte : data) {
        byte = static_cast<std::byte>(distribution(engine));
    }
    return data;
}

// Compressible text with a little variation per line.
inline std::vector<std::byte> pattern_bytes(std::size_t count) {
    std::vector<std::byte> data;
    data.reserve(count);
    std::uint32_t line = 0;
    while (data.size() < count) {
        const std::string text =
            "Digamma solid block line " + std::to_string(line++) + ": lorem ipsum dolor sit amet.\n";
        for (const char character : text) {
            if (data.size() == count) {
                break;
            }
            data.push_back(static_cast<std::byte>(static_cast<unsigned char>(character)));
        }
    }
    return data;
}

inline std::vector<std::byte> bytes_of(std::string_view text) {
    std::vector<std::byte> data;
    data.reserve(text.size());
    for (const char character : text) {
        data.push_back(static_cast<std::byte>(static_cast<unsigned char>(character)));
    }
    return data;
}

// Every file of `expected_root` exists under `actual_root` with identical
// content, and every directory is reproduced.
inline void require_same_tree(const std::filesystem::path& expected_root,
                              const std::filesystem::path& actual_root) {
    for (const std::filesystem::directory_entry& entry :
         std::filesystem::recursive_directory_iterator(expected_root)) {
        const std::filesystem::path relative = std::filesystem::relative(entry.path(), expected_root);
        const std::filesystem::path target = actual_root / relative;
        if (entry.is_directory()) {
            REQUIRE(std::filesystem::is_directory(target));
            continue;
        }
        if (entry.is_regular_file()) {
            REQUIRE(std::filesystem::is_regular_file(target));
            const std::vector<std::byte> expected = read_file(entry.path());
            const std::vector<std::byte> actual = read_file(target);
            REQUIRE_EQ(actual.size(), expected.size());
            REQUIRE(actual == expected);
        }
    }
}

struct InspectedArchive {
    std::vector<std::byte> bytes;
    digamma::format::FileHeader header;
    digamma::format::Footer footer;
    digamma::format::Toc toc;
    std::vector<digamma::format::BlockIndexEntry> blocks;
};

inline InspectedArchive inspect_container(const std::filesystem::path& archive) {
    using namespace digamma::format;

    InspectedArchive result;
    result.bytes = read_file(archive);
    REQUIRE(result.bytes.size() >= kFileHeaderSize);

    const std::span<const std::byte, kFileHeaderSize> header_span(result.bytes.data(),
                                                                 kFileHeaderSize);
    const Result<FileHeader> header = decode_file_header(header_span);
    REQUIRE(header.ok());
    result.header = header.value();

    const Result<FooterLocation> footer = find_footer(result.bytes);
    REQUIRE(footer.ok());
    result.footer = footer.value().footer;

    const Result<ChunkView> toc_chunk = read_chunk(result.bytes, result.footer.toc_offset, true);
    REQUIRE(toc_chunk.ok());
    const Result<Toc> toc = decode_toc(toc_chunk.value().payload);
    REQUIRE(toc.ok());
    result.toc = toc.value();

    if (result.footer.blkx_offset != kNoOffset) {
        const Result<ChunkView> blkx = read_chunk(result.bytes, result.footer.blkx_offset, false);
        REQUIRE(blkx.ok());
        const Result<std::vector<BlockIndexEntry>> index =
            decode_block_index(blkx.value().payload, result.header.block_count);
        REQUIRE(index.ok());
        result.blocks = index.value();
    }
    return result;
}

inline const digamma::format::TocEntry* find_entry(const digamma::format::Toc& toc,
                                                   std::string_view name) {
    for (const digamma::format::TocEntry& entry : toc.entries) {
        const std::string entry_name(reinterpret_cast<const char*>(entry.name.data()),
                                     entry.name.size());
        if (entry_name == name) {
            return &entry;
        }
    }
    return nullptr;
}

}  // namespace roundtrip_test
