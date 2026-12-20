// Differential tests: the shared format reader and the core archive reader
// must agree on the same corpus of archives (valid, corrupted and DGLZ).

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "digamma/core/reader.hpp"
#include "digamma/core/writer.hpp"
#include "digamma/format/block.hpp"
#include "digamma/format/chunk.hpp"
#include "digamma/format/constants.hpp"
#include "digamma/format/file_header.hpp"
#include "digamma/format/footer.hpp"
#include "digamma/format/metadata.hpp"
#include "digamma/format/reader.hpp"
#include "digamma/format/toc.hpp"
#include "digamma/format/writer.hpp"
#include "digamma/util/crc32c.hpp"
#include "test.hpp"
#include "test_util.hpp"

using namespace digamma;
using namespace digamma::format;

namespace {

std::vector<std::byte> text_bytes(std::string_view text) {
    std::vector<std::byte> out;
    out.reserve(text.size());
    for (const char character : text) {
        out.push_back(static_cast<std::byte>(static_cast<unsigned char>(character)));
    }
    return out;
}

void copy_into(std::vector<std::byte>& archive, uint64_t offset, std::span<const std::byte> data) {
    REQUIRE(offset + data.size() <= archive.size());
    for (std::size_t index = 0; index < data.size(); ++index) {
        archive[static_cast<std::size_t>(offset) + index] = data[index];
    }
}

void flip(std::vector<std::byte>& data, std::size_t index) {
    REQUIRE(index < data.size());
    data[index] = static_cast<std::byte>(std::to_integer<uint8_t>(data[index]) ^ 0xFFu);
}

// One 100-byte STORE block, one file entry referencing it, CRC32C checksum.
std::vector<std::byte> make_block_archive() {
    std::vector<std::byte> payload(100);
    for (std::size_t index = 0; index < payload.size(); ++index) {
        payload[index] = static_cast<std::byte>(index & 0xFF);
    }
    const uint32_t checksum = util::crc32c(payload);

    constexpr uint64_t kBlockOffset = 4096;
    BlockHeader block;
    block.block_index = 0;
    block.compressed_size = static_cast<uint32_t>(payload.size());
    block.uncompressed_size = static_cast<uint32_t>(payload.size());
    block.codec_id = kCodecStore;
    block.flags = kBlkfChecksum;
    block.payload_checksum = checksum;
    std::array<std::byte, kBlockHeaderSize> block_header{};
    REQUIRE_EQ(encode_block_header(block, block_header), FormatError::kOk);

    const uint64_t toc_offset = align_up(kBlockOffset + kBlockHeaderSize + payload.size(), 8);

    Toc toc;
    TocEntry file;
    file.type = EntryType::kFile;
    file.name = text_bytes("f");
    file.size = payload.size();
    file.extents = std::vector<Extent>{{0, 0, payload.size()}};
    toc.entries.push_back(file);
    const Result<std::vector<std::byte>> toc_payload = encode_toc(toc);
    REQUIRE(toc_payload.ok());
    const std::vector<std::byte> toc_chunk = build_store_chunk(kChunkToc, 1, toc_payload.value());

    const uint64_t blkx_offset = toc_offset + toc_chunk.size();
    std::vector<BlockIndexEntry> index(1);
    index[0].offset = kBlockOffset;
    index[0].compressed_size = static_cast<uint32_t>(payload.size());
    index[0].uncompressed_size = static_cast<uint32_t>(payload.size());
    index[0].codec_id = kCodecStore;
    index[0].flags = kBlkfChecksum;
    index[0].checksum_alg = 1;
    index[0].checksum = checksum;
    const std::vector<std::byte> blkx_payload = encode_block_index(index);
    const std::vector<std::byte> blkx_chunk = build_store_chunk(kChunkBlkx, 1, blkx_payload);

    const uint64_t footer_offset = blkx_offset + blkx_chunk.size();
    const uint64_t archive_size = footer_offset + kFooterSize;

    FileHeader header;
    header.toc_offset = toc_offset;
    header.blkx_offset = blkx_offset;
    header.pathx_offset = kNoOffset;
    header.total_size_original = payload.size();
    header.total_size_payload = payload.size();
    header.block_count = 1;
    header.entry_count = 1;
    header.flags_optional = kHdrfBlkx;

    std::vector<std::byte> archive(static_cast<std::size_t>(archive_size), std::byte{0});
    std::array<std::byte, kFileHeaderSize> header_bytes{};
    REQUIRE_EQ(encode_file_header(header, header_bytes), FormatError::kOk);
    copy_into(archive, 0, header_bytes);
    copy_into(archive, kBlockOffset, block_header);
    copy_into(archive, kBlockOffset + kBlockHeaderSize, payload);
    copy_into(archive, toc_offset, toc_chunk);
    copy_into(archive, blkx_offset, blkx_chunk);

    Footer footer;
    footer.archive_size = archive_size;
    footer.toc_offset = toc_offset;
    footer.blkx_offset = blkx_offset;
    footer.pathx_offset = kNoOffset;
    footer.toc_size = static_cast<uint32_t>(toc_payload.value().size());
    footer.blkx_size = static_cast<uint32_t>(blkx_payload.size());
    footer.flags = 0;
    std::array<std::byte, kFooterSize> footer_bytes{};
    REQUIRE_EQ(encode_footer(footer, footer_bytes), FormatError::kOk);
    copy_into(archive, footer_offset, footer_bytes);
    return archive;
}

std::vector<std::byte> make_meta_pathx_archive() {
    MetaInfo meta;
    meta.creator_name = text_bytes("Digamma");
    meta.os = uint8_t{1};
    const std::vector<std::byte> meta_payload = encode_meta(meta);
    const std::vector<std::byte> meta_chunk = build_store_chunk(kChunkMeta, 1, meta_payload);

    Toc toc;
    TocEntry dir;
    dir.type = EntryType::kDir;
    dir.name = text_bytes("d");
    toc.entries.push_back(dir);
    const Result<std::vector<std::byte>> toc_payload = encode_toc(toc);
    REQUIRE(toc_payload.ok());
    const std::vector<std::byte> toc_chunk = build_store_chunk(kChunkToc, 1, toc_payload.value());

    Pathx pathx;
    pathx.entries = {PathxEntry{0, text_bytes("d")}};
    const std::vector<std::byte> pathx_payload = encode_pathx(pathx);
    const std::vector<std::byte> pathx_chunk = build_store_chunk(kChunkPathx, 1, pathx_payload);

    const uint64_t toc_offset = align_up(kFileHeaderSize + meta_chunk.size(), kDefaultBlockAlignment);
    const uint64_t pathx_offset = toc_offset + toc_chunk.size();
    const uint64_t footer_offset = pathx_offset + pathx_chunk.size();
    const uint64_t archive_size = footer_offset + kFooterSize;

    FileHeader header;
    header.flags_optional = kHdrfMeta | kHdrfPathx;
    header.toc_offset = toc_offset;
    header.blkx_offset = kNoOffset;
    header.pathx_offset = pathx_offset;
    header.block_count = 0;
    header.entry_count = 1;

    std::vector<std::byte> archive(static_cast<std::size_t>(archive_size), std::byte{0});
    std::array<std::byte, kFileHeaderSize> header_bytes{};
    REQUIRE_EQ(encode_file_header(header, header_bytes), FormatError::kOk);
    copy_into(archive, 0, header_bytes);
    copy_into(archive, kFileHeaderSize, meta_chunk);
    copy_into(archive, toc_offset, toc_chunk);
    copy_into(archive, pathx_offset, pathx_chunk);

    Footer footer;
    footer.archive_size = archive_size;
    footer.toc_offset = toc_offset;
    footer.blkx_offset = kNoOffset;
    footer.pathx_offset = pathx_offset;
    footer.toc_size = static_cast<uint32_t>(toc_payload.value().size());
    footer.pathx_size = static_cast<uint32_t>(pathx_payload.size());
    footer.flags = 0;
    std::array<std::byte, kFooterSize> footer_bytes{};
    REQUIRE_EQ(encode_footer(footer, footer_bytes), FormatError::kOk);
    copy_into(archive, footer_offset, footer_bytes);
    return archive;
}

std::vector<std::byte> make_two_entry_archive() {
    Toc toc;
    TocEntry dir;
    dir.type = EntryType::kDir;
    dir.name = text_bytes("d");
    toc.entries.push_back(dir);
    TocEntry file;
    file.type = EntryType::kFile;
    file.name = text_bytes("f.txt");
    file.parent = 0;
    file.size = 0;
    file.extents = std::vector<Extent>{};
    toc.entries.push_back(file);

    const Result<std::vector<std::byte>> archive = build_archive_no_blocks(toc);
    REQUIRE(archive.ok());
    return archive.value();
}

struct Diff {
    bool format_ok = false;
    FormatError format_error = FormatError::kOk;
    uint64_t format_blocks = 0;
    uint64_t format_entries = 0;
    bool core_ok = false;
    uint64_t core_blocks = 0;
    uint64_t core_entries = 0;
};

// Runs both readers on the same file. The format reader uses the default
// StoreOnlyDecoder: block payloads are not decoded at open, so a DGLZ archive
// is still readable at the container level.
Diff run_diff(const std::filesystem::path& path) {
    Diff diff;
    Result<ArchiveReader> reader = ArchiveReader::open_file(path);
    diff.format_ok = reader.ok();
    if (reader.ok()) {
        diff.format_blocks = reader.value().block_count();
        diff.format_entries = reader.value().toc().entries.size();
    } else {
        diff.format_error = reader.error();
    }

    core::Result<core::ArchiveInfo> info = core::inspect_archive(path);
    diff.core_ok = info.ok();
    if (info.ok()) {
        diff.core_blocks = info.value().block_count;
        diff.core_entries = info.value().entry_count;
    }
    return diff;
}

void require_agree(const Diff& diff) {
    REQUIRE_EQ(diff.format_ok, diff.core_ok);
    if (diff.format_ok) {
        REQUIRE_EQ(diff.format_blocks, diff.core_blocks);
        REQUIRE_EQ(diff.format_entries, diff.core_entries);
    }
}

}  // namespace

TEST(reader_differential_valid_corpus) {
    roundtrip_test::TempTree tree;
    const std::vector<std::pair<std::string, std::vector<std::byte>>> corpus = {
        {"empty.v6", build_empty_archive()},
        {"entries.v6", make_two_entry_archive()},
        {"block.v6", make_block_archive()},
        {"meta_pathx.v6", make_meta_pathx_archive()},
    };
    for (const auto& [name, bytes] : corpus) {
        tree.write_bytes(name, bytes);
        require_agree(run_diff(tree.root() / name));
    }
}

TEST(reader_differential_corruption_corpus) {
    roundtrip_test::TempTree tree;
    const std::vector<std::byte> base = make_block_archive();

    std::vector<std::pair<std::string, std::vector<std::byte>>> corpus;
    const Result<FooterLocation> footer = find_footer(base);
    REQUIRE(footer.ok());
    const std::uint64_t toc_offset = footer.value().footer.toc_offset;
    {
        std::vector<std::byte> bytes = base;
        flip(bytes, 0x64);  // header CRC
        corpus.emplace_back("bad_header_crc.v6", std::move(bytes));
    }
    {
        std::vector<std::byte> bytes = base;
        flip(bytes, bytes.size() - kFooterSize + 0x38);  // footer CRC
        corpus.emplace_back("bad_footer_crc.v6", std::move(bytes));
    }
    {
        std::vector<std::byte> bytes = base;
        flip(bytes, static_cast<std::size_t>(toc_offset + kChunkHeaderSize));  // TOC payload
        corpus.emplace_back("bad_toc_crc.v6", std::move(bytes));
    }
    {
        std::vector<std::byte> bytes = base;
        bytes.resize(bytes.size() - 8);  // truncated footer
        corpus.emplace_back("truncated.v6", std::move(bytes));
    }
    {
        std::vector<std::byte> bytes = base;
        flip(bytes, 0);  // header magic
        corpus.emplace_back("bad_magic.v6", std::move(bytes));
    }
    {
        std::vector<std::byte> bytes = base;
        bytes[200] = std::byte{0xAA};  // non-zero padding before the first block
        corpus.emplace_back("nonzero_padding.v6", std::move(bytes));
    }

    for (const auto& [name, bytes] : corpus) {
        tree.write_bytes(name, bytes);
        const Diff diff = run_diff(tree.root() / name);
        // Both readers must reject the same file; neither may be more lenient.
        REQUIRE(!diff.format_ok);
        REQUIRE(!diff.core_ok);
    }
}

TEST(reader_differential_dglz_archive) {
    roundtrip_test::TempTree tree;
    // Compressible data so the writer really emits DGLZ blocks.
    std::string text;
    for (int index = 0; index < 4096; ++index) {
        text += "digamma compressible block ";
    }
    tree.write_text("src/data.txt", text);

    const std::filesystem::path archive = tree.root() / "dglz.v6";
    core::AddOptions options;
    options.block_size = 256u * 1024u;
    options.compression = core::Compression::kFast;
    const std::array<std::filesystem::path, 1> items{tree.root() / "src"};
    REQUIRE(core::create_archive(archive, items, options).ok());

    const Diff diff = run_diff(archive);
    require_agree(diff);
    REQUIRE(diff.format_ok);

    // The old format reader rejected every non-STORE block at open. The merged
    // reader must accept them (payloads are decoded on demand by core).
    Result<ArchiveReader> reader = ArchiveReader::open_file(archive);
    REQUIRE(reader.ok());
    bool saw_compressed_block = false;
    for (const BlockInfo& block : reader.value().blocks()) {
        if (block.header.codec_id != kCodecStore) {
            saw_compressed_block = true;
        }
    }
    REQUIRE(saw_compressed_block);
}
