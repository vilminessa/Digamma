#pragma once

// Helpers shared by the round-trip tests: an RAII temporary tree, deterministic
// data generators, tree comparison and archive inspection through the format
// layer (format::ArchiveReader refuses DGLZ blocks by design, so tests that
// need the block index use the lower-level format primitives).

#include <algorithm>
#include <array>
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

#include "digamma/codec/dglz/dglz.hpp"
#include "digamma/codec/dglz/params.hpp"
#include "digamma/format/block.hpp"
#include "digamma/format/chunk.hpp"
#include "digamma/format/constants.hpp"
#include "digamma/format/file_header.hpp"
#include "digamma/format/footer.hpp"
#include "digamma/format/toc.hpp"
#include "digamma/fs/path.hpp"
#include "digamma/util/byte_io.hpp"
#include "digamma/util/crc32c.hpp"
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

// One codec table entry for build_manual_archive().
struct ManualCodecEntry {
    std::uint16_t codec_id = 0;
    std::string name;
    std::vector<std::byte> params;
};

// Builds a minimal one-file, one-block archive by hand: the block payload is
// stored verbatim under `block_codec_id` and `codecs` becomes the TOC codec
// table. Lets tests describe codecs (and parameters) the writer never emits.
inline std::vector<std::byte> build_manual_archive(std::span<const std::byte> plain,
                                                  std::uint16_t block_codec_id,
                                                  std::span<const std::byte> block_payload,
                                                  const std::vector<ManualCodecEntry>& codecs) {
    using namespace digamma::format;

    const std::uint32_t checksum = digamma::util::crc32c(plain);
    const std::uint64_t block_start = align_up(kFileHeaderSize, kDefaultBlockAlignment);

    BlockHeader block;
    block.block_index = 0;
    block.compressed_size = static_cast<std::uint32_t>(block_payload.size());
    block.uncompressed_size = static_cast<std::uint32_t>(plain.size());
    block.codec_id = block_codec_id;
    block.flags = kBlkfChecksum | (block_codec_id == kCodecStore ? 0 : kBlkfCompressed);
    block.payload_checksum = checksum;
    std::array<std::byte, kBlockHeaderSize> block_header{};
    REQUIRE_EQ(encode_block_header(block, block_header), FormatError::kOk);

    BlockIndexEntry index;
    index.offset = block_start;
    index.compressed_size = block.compressed_size;
    index.uncompressed_size = block.uncompressed_size;
    index.codec_id = block_codec_id;
    index.flags = block.flags;
    index.checksum_alg = 1;
    index.checksum = checksum;
    const std::array<BlockIndexEntry, 1> index_array{index};
    const std::vector<std::byte> blkx_payload = encode_block_index(index_array);

    Toc toc;
    toc.toc_flags = kTocfNamesUtf8;
    for (const ManualCodecEntry& codec : codecs) {
        CodecInfo info;
        info.codec_id = codec.codec_id;
        info.name = bytes_of(codec.name);
        info.params = codec.params;
        toc.codecs.push_back(std::move(info));
    }
    TocEntry entry;
    entry.type = EntryType::kFile;
    entry.name = bytes_of("data.bin");
    entry.size = plain.size();
    entry.extents = std::vector<Extent>{Extent{0, 0, plain.size()}};
    toc.entries.push_back(std::move(entry));

    const digamma::format::Result<std::vector<std::byte>> toc_payload = encode_toc(toc);
    REQUIRE(toc_payload.ok());
    const std::vector<std::byte> toc_chunk = build_store_chunk(kChunkToc, 1, toc_payload.value());
    const std::vector<std::byte> blkx_chunk = build_store_chunk(kChunkBlkx, 1, blkx_payload);

    const std::uint64_t after_block = block_start + kBlockHeaderSize + block_payload.size();
    const std::uint64_t toc_offset = align_up(after_block, 8);
    const std::uint64_t blkx_offset = toc_offset + toc_chunk.size();
    const std::uint64_t footer_offset = blkx_offset + blkx_chunk.size();
    const std::uint64_t archive_size = footer_offset + kFooterSize;

    FileHeader header;
    header.flags_optional = kHdrfNamesUtf8 | kHdrfSolid | kHdrfBlkx;
    header.toc_offset = toc_offset;
    header.blkx_offset = blkx_offset;
    header.pathx_offset = kNoOffset;
    header.total_size_original = plain.size();
    header.total_size_payload = block_payload.size();
    header.block_count = 1;
    header.entry_count = 1;
    header.block_alignment = kDefaultBlockAlignment;
    header.default_block_size = kDefaultBlockSize;
    std::array<std::byte, kFileHeaderSize> header_bytes{};
    REQUIRE_EQ(encode_file_header(header, header_bytes), FormatError::kOk);

    Footer footer;
    footer.archive_size = archive_size;
    footer.toc_offset = toc_offset;
    footer.blkx_offset = blkx_offset;
    footer.pathx_offset = kNoOffset;
    footer.toc_size = static_cast<std::uint32_t>(toc_payload.value().size());
    footer.blkx_size = static_cast<std::uint32_t>(blkx_payload.size());
    footer.pathx_size = 0;
    std::array<std::byte, kFooterSize> footer_bytes{};
    REQUIRE_EQ(encode_footer(footer, footer_bytes), FormatError::kOk);

    std::vector<std::byte> archive(static_cast<std::size_t>(archive_size), std::byte{0});
    const auto put = [&archive](std::uint64_t offset, std::span<const std::byte> bytes) {
        std::copy(bytes.begin(), bytes.end(),
                  archive.begin() + static_cast<std::ptrdiff_t>(offset));
    };
    put(0, header_bytes);
    put(block_start, block_header);
    put(block_start + kBlockHeaderSize, block_payload);
    put(toc_offset, toc_chunk);
    put(blkx_offset, blkx_chunk);
    put(footer_offset, footer_bytes);
    return archive;
}

// Builds a one-block DGLZ archive, so tests can pick codec parameters the
// writer never exposes. `table_params` is the raw params blob of the TOC codec
// table entry; empty means "no table entry" (the reader then uses defaults).
inline std::vector<std::byte> build_dglz_archive(std::span<const std::byte> data,
                                                const digamma::codec::dglz::Config& encode_config,
                                                std::span<const std::byte> table_params) {
    const digamma::codec::dglz::Result compressed = digamma::codec::dglz::compress(data, encode_config);
    REQUIRE(compressed.ok());
    std::vector<ManualCodecEntry> codecs;
    if (!table_params.empty()) {
        codecs.push_back(ManualCodecEntry{digamma::format::kCodecDglz, "dglz",
                                          std::vector<std::byte>(table_params.begin(),
                                                                 table_params.end())});
    }
    return build_manual_archive(data, digamma::format::kCodecDglz, compressed.bytes, codecs);
}
// Rewrites one BLKX record's checksum_alg and refreshes the BLKX chunk CRC,
// simulating an archive written with a reserved checksum algorithm.
inline void patch_block_checksum_alg(const std::filesystem::path& archive,
                                     std::uint64_t block_index, std::uint32_t algorithm) {
    const InspectedArchive inspected = inspect_container(archive);
    REQUIRE(block_index < inspected.blocks.size());
    REQUIRE(inspected.footer.blkx_offset != digamma::format::kNoOffset);

    std::vector<std::byte> bytes = read_file(archive);
    const std::uint64_t blkx_offset = inspected.footer.blkx_offset;
    const std::uint64_t payload_offset = blkx_offset + digamma::format::kChunkHeaderSize;
    const std::uint64_t payload_size = inspected.footer.blkx_size;
    REQUIRE((block_index + 1) * digamma::format::kBlockIndexEntrySize <= payload_size);

    digamma::util::store_u32_le(
        bytes.data() + static_cast<std::size_t>(payload_offset) +
            static_cast<std::size_t>(block_index) * digamma::format::kBlockIndexEntrySize + 0x14,
        algorithm);
    const std::uint32_t crc = digamma::util::crc32c(std::span<const std::byte>(bytes).subspan(
        static_cast<std::size_t>(payload_offset), static_cast<std::size_t>(payload_size)));
    digamma::util::store_u32_le(bytes.data() + static_cast<std::size_t>(blkx_offset) + 0x18, crc);
    write_file(archive, bytes);
}

}  // namespace roundtrip_test
