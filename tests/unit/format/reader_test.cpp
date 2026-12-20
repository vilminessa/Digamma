// Reader tests over fully assembled archives (blocks, META, PATHX).

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/format/block.hpp"
#include "digamma/format/chunk.hpp"
#include "digamma/format/constants.hpp"
#include "digamma/format/file_header.hpp"
#include "digamma/format/footer.hpp"
#include "digamma/format/metadata.hpp"
#include "digamma/format/reader.hpp"
#include "digamma/format/toc.hpp"
#include "digamma/util/crc32c.hpp"
#include "format_test_util.hpp"
#include "test.hpp"

using namespace digamma::format;
using namespace format_test;

namespace {

void copy_into(std::vector<std::byte>& archive, uint64_t offset, std::span<const std::byte> data) {
    REQUIRE(offset + data.size() <= archive.size());
    for (std::size_t index = 0; index < data.size(); ++index) {
        archive[static_cast<std::size_t>(offset) + index] = data[index];
    }
}

std::vector<std::byte> make_block_archive(uint32_t checksum_alg) {
    std::vector<std::byte> payload(100);
    for (std::size_t index = 0; index < payload.size(); ++index) {
        payload[index] = static_cast<std::byte>(index & 0xFF);
    }
    const uint32_t checksum = digamma::util::crc32c(payload);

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
    index[0].checksum_alg = checksum_alg;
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

}  // namespace

TEST(format_reader_block_archive) {
    const std::vector<std::byte> archive = make_block_archive(1);
    const Result<ArchiveReader> reader = ArchiveReader::open(archive);
    REQUIRE(reader.ok());
    REQUIRE_EQ(reader.value().block_count(), uint64_t{1});
    REQUIRE_EQ(reader.value().blocks()[0].index.offset, uint64_t{4096});
    REQUIRE_EQ(reader.value().blocks()[0].header.uncompressed_size, uint32_t{100});
    REQUIRE(reader.value().blocks()[0].checksum_supported);  // CRC32C is a supported algorithm
    REQUIRE_EQ(reader.value().toc().entries.size(), std::size_t{1});
    REQUIRE_EQ(reader.value().toc().entries[0].extents->size(), std::size_t{1});
}

TEST(format_reader_block_archive_unknown_checksum_is_skipped) {
    // checksum_alg 4 (BLAKE3-32) is not implemented: the block is accepted
    // without verifying the checksum, but the caller is told about it.
    const std::vector<std::byte> archive = make_block_archive(4);
    const Result<ArchiveReader> reader = ArchiveReader::open(archive);
    REQUIRE(reader.ok());
    REQUIRE_EQ(reader.value().block_count(), uint64_t{1});
    REQUIRE(!reader.value().blocks()[0].checksum_supported);
}

TEST(format_reader_block_archive_checksum_checked_at_load) {
    std::vector<std::byte> archive = make_block_archive(1);
    flip_byte(archive, 4096 + kBlockHeaderSize + 10);  // corrupt the stored payload
    const Result<ArchiveReader> reader = ArchiveReader::open(archive);
    // Structures are still valid: open only validates the container (level `l`).
    REQUIRE(reader.ok());
    REQUIRE(reader.value().blocks()[0].checksum_supported);
    // The payload checksum is checked when the block is loaded (level `t`/`x`).
    const Result<std::vector<std::byte>> payload = reader.value().read_block_payload(0);
    REQUIRE(payload.ok());
    REQUIRE(digamma::util::crc32c(payload.value()) !=
            static_cast<uint32_t>(reader.value().blocks()[0].index.checksum));
}

TEST(format_reader_meta_and_pathx) {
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

    const Result<ArchiveReader> reader = ArchiveReader::open(archive);
    REQUIRE(reader.ok());
    REQUIRE(reader.value().has_meta());
    REQUIRE(reader.value().meta().creator_name.has_value());
    REQUIRE_EQ(hex_text(*reader.value().meta().creator_name), hex_text(text_bytes("Digamma")));
    REQUIRE(reader.value().has_pathx());
    REQUIRE_EQ(reader.value().pathx().entries.size(), std::size_t{1});
    REQUIRE_EQ(hex_text(reader.value().pathx().entries[0].path), hex_text(text_bytes("d")));
    REQUIRE_EQ(reader.value().toc().entries.size(), std::size_t{1});
}

TEST(format_reader_rejects_trailing_data) {
    std::vector<std::byte> archive = make_block_archive(1);
    archive.push_back(std::byte{0});
    // archive_size no longer matches the real size: the footer is not accepted.
    const Result<ArchiveReader> reader = ArchiveReader::open(archive);
    REQUIRE(!reader.ok());
    REQUIRE(reader.error() == FormatError::kFooterNotFound);
}
