// Round-trip tests: encode a model, decode it, encode again and compare bytes.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "digamma/format/block.hpp"
#include "digamma/format/chunk.hpp"
#include "digamma/format/constants.hpp"
#include "digamma/format/file_header.hpp"
#include "digamma/format/footer.hpp"
#include "digamma/format/metadata.hpp"
#include "digamma/format/reader.hpp"
#include "digamma/format/serialize.hpp"
#include "digamma/format/toc.hpp"
#include "digamma/util/crc32c.hpp"
#include "format_test_util.hpp"
#include "test.hpp"

using namespace digamma::format;
using namespace format_test;

TEST(format_roundtrip_file_header) {
    FileHeader header;
    header.flags_optional = kHdrfStreamed | kHdrfNamesUtf8;
    header.toc_offset = kNoOffset;  // allowed: streamed
    header.blkx_offset = kNoOffset;
    header.pathx_offset = 0x1234;
    header.total_size_original = kNoOffset;
    header.total_size_payload = kNoOffset;
    header.block_count = kNoOffset;
    header.entry_count = kNoOffset;
    header.block_alignment = 65536;
    header.default_block_size = 256u * 1024u;
    header.creator_version = 0x0002'0304;

    std::array<std::byte, kFileHeaderSize> bytes{};
    REQUIRE_EQ(encode_file_header(header, bytes), FormatError::kOk);

    const Result<FileHeader> decoded = decode_file_header(bytes);
    REQUIRE(decoded.ok());
    REQUIRE_EQ(decoded.value().format_version, header.format_version);
    REQUIRE_EQ(decoded.value().min_reader_version, header.min_reader_version);
    REQUIRE_EQ(decoded.value().header_size, header.header_size);
    REQUIRE_EQ(decoded.value().flags_optional, header.flags_optional);
    REQUIRE_EQ(decoded.value().toc_offset, header.toc_offset);
    REQUIRE_EQ(decoded.value().pathx_offset, header.pathx_offset);
    REQUIRE_EQ(decoded.value().block_count, kNoOffset);
    REQUIRE_EQ(decoded.value().block_alignment, header.block_alignment);
    REQUIRE_EQ(decoded.value().default_block_size, header.default_block_size);
    REQUIRE_EQ(decoded.value().creator_version, header.creator_version);
    REQUIRE(decoded.value().streamed());
}

TEST(format_file_header_sentinel_requires_streamed) {
    FileHeader header;
    header.toc_offset = kNoOffset;  // not streamed
    std::array<std::byte, kFileHeaderSize> bytes{};
    REQUIRE_EQ(encode_file_header(header, bytes), FormatError::kOk);
    const Result<FileHeader> decoded = decode_file_header(bytes);
    REQUIRE(!decoded.ok());
    REQUIRE(decoded.error() == FormatError::kSentinelNotAllowed);
}

TEST(format_file_header_rejects_bad_limits) {
    FileHeader header;
    std::array<std::byte, kFileHeaderSize> bytes{};
    header.block_alignment = 1024;
    REQUIRE_EQ(encode_file_header(header, bytes), FormatError::kBadAlignment);
    header.block_alignment = 4096;
    header.default_block_size = 100;
    REQUIRE_EQ(encode_file_header(header, bytes), FormatError::kBadBlockSize);
}

TEST(format_roundtrip_footer) {
    Footer footer;
    footer.archive_size = 0x123456789;
    footer.toc_offset = 0x1000;
    footer.blkx_offset = 0x2000;
    footer.pathx_offset = kNoOffset;
    footer.toc_size = 123;
    footer.blkx_size = 64;
    footer.pathx_size = 0;
    footer.flags = 0x5;

    std::array<std::byte, kFooterSize> bytes{};
    REQUIRE_EQ(encode_footer(footer, bytes), FormatError::kOk);
    const Result<Footer> decoded = decode_footer(bytes);
    REQUIRE(decoded.ok());
    REQUIRE_EQ(decoded.value().archive_size, footer.archive_size);
    REQUIRE_EQ(decoded.value().toc_offset, footer.toc_offset);
    REQUIRE_EQ(decoded.value().blkx_offset, footer.blkx_offset);
    REQUIRE_EQ(decoded.value().pathx_offset, kNoOffset);
    REQUIRE_EQ(decoded.value().toc_size, footer.toc_size);
    REQUIRE_EQ(decoded.value().blkx_size, footer.blkx_size);
    REQUIRE_EQ(decoded.value().flags, footer.flags);
}

TEST(format_roundtrip_chunk) {
    const std::vector<std::byte> payload = text_bytes("hello chunk!");
    const std::vector<std::byte> chunk = build_store_chunk(kChunkToc, 1, payload);

    const Result<ChunkData> view = read_chunk(chunk, 0, true);
    REQUIRE(view.ok());
    REQUIRE_EQ(view.value().header.type, kChunkToc);
    REQUIRE_EQ(view.value().header.version, uint16_t{1});
    REQUIRE_EQ(view.value().header.payload_size, static_cast<uint64_t>(payload.size()));
    REQUIRE_EQ(view.value().header.stored_size, static_cast<uint64_t>(payload.size()));
    REQUIRE_EQ(view.value().next_offset, static_cast<uint64_t>(chunk.size()));
    REQUIRE_EQ(hex_text(view.value().payload), hex_text(payload));
}

TEST(format_roundtrip_block_header) {
    BlockHeader block;
    block.block_index = 7;
    block.compressed_size = 1000;
    block.uncompressed_size = 1000;
    block.codec_id = kCodecStore;
    block.flags = kBlkfChecksum;
    block.payload_checksum = 0xDEADBEEFCAFEull;

    std::array<std::byte, kBlockHeaderSize> bytes{};
    REQUIRE_EQ(encode_block_header(block, bytes), FormatError::kOk);
    const Result<BlockHeader> decoded = decode_block_header(bytes);
    REQUIRE(decoded.ok());
    REQUIRE_EQ(decoded.value().block_index, block.block_index);
    REQUIRE_EQ(decoded.value().compressed_size, block.compressed_size);
    REQUIRE_EQ(decoded.value().uncompressed_size, block.uncompressed_size);
    REQUIRE_EQ(decoded.value().codec_id, block.codec_id);
    REQUIRE_EQ(decoded.value().flags, block.flags);
    REQUIRE_EQ(decoded.value().payload_checksum, block.payload_checksum);
    REQUIRE(decoded.value().hdr_crc32c != 0);
}

TEST(format_roundtrip_blkx) {
    std::vector<BlockIndexEntry> entries(2);
    entries[0].offset = 4096;
    entries[0].compressed_size = 100;
    entries[0].uncompressed_size = 100;
    entries[0].codec_id = kCodecStore;
    entries[0].flags = kBlkfChecksum;
    entries[0].checksum_alg = 1;
    entries[0].checksum = 0x1234;
    entries[1].offset = 8192;
    entries[1].compressed_size = 200;
    entries[1].uncompressed_size = 200;
    entries[1].codec_id = kCodecStore;
    entries[1].flags = 0;
    entries[1].checksum_alg = 0;
    entries[1].checksum = 0;

    const std::vector<std::byte> payload = encode_block_index(entries);
    REQUIRE_EQ(payload.size(), std::size_t{64});
    const Result<std::vector<BlockIndexEntry>> decoded = decode_block_index(payload, 2);
    REQUIRE(decoded.ok());
    REQUIRE_EQ(decoded.value().size(), std::size_t{2});
    REQUIRE_EQ(decoded.value()[0].offset, uint64_t{4096});
    REQUIRE_EQ(decoded.value()[0].checksum_alg, uint32_t{1});
    REQUIRE_EQ(decoded.value()[0].checksum, uint64_t{0x1234});
    REQUIRE_EQ(decoded.value()[1].compressed_size, uint32_t{200});

    REQUIRE(!decode_block_index(payload, 3).ok());  // wrong count
}

TEST(format_roundtrip_pathx) {
    Pathx pathx;
    pathx.entries = {
        PathxEntry{0, text_bytes("d")},
        PathxEntry{1, text_bytes("d/f.txt")},
        PathxEntry{2, text_bytes("файл")},
    };
    const std::vector<std::byte> payload = encode_pathx(pathx);

    const Result<Pathx> decoded = decode_pathx(payload, 3);
    REQUIRE(decoded.ok());
    REQUIRE_EQ(decoded.value().entries.size(), std::size_t{3});
    REQUIRE_EQ(hex_text(decoded.value().entries[1].path), hex_text(text_bytes("d/f.txt")));

    // Records pointing past entry_count are ignored but still consumed.
    const Result<Pathx> dropped = decode_pathx(payload, 2);
    REQUIRE(dropped.ok());
    REQUIRE_EQ(dropped.value().entries.size(), std::size_t{2});
}

TEST(format_roundtrip_meta) {
    MetaInfo meta;
    meta.creator_name = text_bytes("Digamma");
    meta.creator_version = text_bytes("1.0.0");
    meta.created_ns = -42;
    meta.os = uint8_t{1};
    meta.comment = text_bytes("comment");
    meta.source_root = SourceRoot{0, text_bytes("C:/root")};
    meta.compression_mode = text_bytes("fast");
    meta.unknown = {MetaField{0x99, {std::byte{7}, std::byte{8}}}};

    const std::vector<std::byte> payload = encode_meta(meta);
    const Result<MetaInfo> decoded = decode_meta(payload);
    REQUIRE(decoded.ok());
    REQUIRE(decoded.value().creator_name.has_value());
    REQUIRE_EQ(hex_text(*decoded.value().creator_name), hex_text(text_bytes("Digamma")));
    REQUIRE(decoded.value().created_ns.has_value());
    REQUIRE_EQ(*decoded.value().created_ns, int64_t{-42});
    REQUIRE_EQ(*decoded.value().os, uint8_t{1});
    REQUIRE_EQ(decoded.value().source_root->encoding, uint8_t{0});
    REQUIRE_EQ(decoded.value().unknown.size(), std::size_t{1});
    REQUIRE_EQ(decoded.value().unknown[0].key, uint64_t{0x99});

    // Byte-exact re-encode.
    REQUIRE_EQ(hex_text(encode_meta(decoded.value())), hex_text(payload));
}

namespace {

Toc make_rich_toc() {
    Toc toc;
    toc.time_base = -123456789;
    toc.toc_flags = kTocfTimes | kTocfNamesUtf8;

    CodecInfo codec;
    codec.codec_id = kCodecDglz;
    codec.name = text_bytes("dglz");
    codec.params = {std::byte{1}, std::byte{2}};
    toc.codecs.push_back(std::move(codec));

    TocEntry dir;
    dir.type = EntryType::kDir;
    dir.name = text_bytes("d");
    dir.mode = 0x1ED;  // 0755
    dir.mtime = -5;
    toc.entries.push_back(dir);

    TocEntry file;
    file.type = EntryType::kFile;
    file.name = text_bytes("f.txt");
    file.parent = 0;
    file.size = 160;
    file.extents = std::vector<Extent>{{0, 0, 100}, {0, 100, 50}, {2, 0, 10}};
    FileHash hash;
    hash.algorithm = 1;
    for (std::size_t index = 0; index < hash.digest.size(); ++index) {
        hash.digest[index] = static_cast<std::byte>(index);
    }
    file.file_hash = hash;
    file.ctime = 1234567890123;
    toc.entries.push_back(file);

    TocEntry symlink;
    symlink.type = EntryType::kSymlink;
    symlink.name = text_bytes("link");
    symlink.parent = 0;
    symlink.symlink_target = SymlinkTarget{1, text_bytes("target/path")};
    toc.entries.push_back(symlink);

    TocEntry hardlink;
    hardlink.type = EntryType::kHardlink;
    hardlink.name = text_bytes("hard");
    hardlink.parent = 0;
    hardlink.link_group = 1;  // first hardlink points at file #1
    toc.entries.push_back(hardlink);

    TocEntry empty_dir;
    empty_dir.type = EntryType::kDir;
    empty_dir.name = text_bytes("empty");
    empty_dir.parent = 0;
    toc.entries.push_back(empty_dir);

    TocEntry cyrillic;
    cyrillic.type = EntryType::kFile;
    cyrillic.name = text_bytes("файл");
    cyrillic.size = 0;
    cyrillic.extents = std::vector<Extent>{};
    cyrillic.extra = std::vector<ExtraField>{
        ExtraField{kExtraSourcePath, text_bytes("C:/tmp")},
        ExtraField{0x63, {std::byte{9}}},
    };
    cyrillic.unsafe_path = true;
    toc.entries.push_back(cyrillic);

    TocEntry raw;
    raw.type = EntryType::kOther;
    raw.name = {std::byte{0xFF}, std::byte{0xFE}, std::byte{'A'}};
    raw.name_encoding = 1;
    raw.dos_attr = 0x20;
    raw.atime = -1;
    toc.entries.push_back(raw);

    return toc;
}

}  // namespace

TEST(format_roundtrip_toc_rich) {
    const Toc toc = make_rich_toc();
    const Result<std::vector<std::byte>> encoded = encode_toc(toc);
    REQUIRE(encoded.ok());

    const Result<Toc> decoded = decode_toc(encoded.value());
    REQUIRE(decoded.ok());
    const Toc& back = decoded.value();

    REQUIRE_EQ(back.entries.size(), std::size_t{7});
    REQUIRE_EQ(back.codecs.size(), std::size_t{1});
    REQUIRE_EQ(back.codecs[0].codec_id, kCodecDglz);
    REQUIRE_EQ(back.time_base, toc.time_base);
    REQUIRE((back.toc_flags & kTocfCodecTable) != 0);
    REQUIRE((back.toc_flags & kTocfTimes) != 0);

    REQUIRE(back.entries[0].type == EntryType::kDir);
    REQUIRE_EQ(back.entries[0].mode, std::optional<uint32_t>{0x1ED});
    REQUIRE_EQ(back.entries[0].mtime, std::optional<int64_t>{-5});

    REQUIRE(back.entries[1].extents.has_value());
    REQUIRE_EQ(back.entries[1].extents->size(), std::size_t{3});
    REQUIRE_EQ((*back.entries[1].extents)[2].block, uint64_t{2});
    REQUIRE_EQ(back.entries[1].file_hash->algorithm, uint8_t{1});

    REQUIRE(back.entries[3].type == EntryType::kHardlink);
    REQUIRE_EQ(back.entries[3].link_group, std::optional<uint64_t>{1});

    REQUIRE(back.entries[5].extra.has_value());
    REQUIRE_EQ(back.entries[5].extra->size(), std::size_t{2});
    REQUIRE_EQ((*back.entries[5].extra)[0].pid, kExtraSourcePath);
    REQUIRE(back.entries[5].unsafe_path);

    REQUIRE_EQ(back.entries[6].name_encoding, uint8_t{1});
    REQUIRE_EQ(back.entries[6].dos_attr, std::optional<uint32_t>{0x20});
    REQUIRE_EQ(back.entries[6].atime, std::optional<int64_t>{-1});

    // Byte-exact re-encode.
    const Result<std::vector<std::byte>> reencoded = encode_toc(back);
    REQUIRE(reencoded.ok());
    REQUIRE_EQ(hex_text(reencoded.value()), hex_text(encoded.value()));
}

TEST(format_roundtrip_archive_with_entries) {
    const Toc toc = make_rich_toc();
    // Extents reference blocks 0 and 2, so the reader needs matching block sizes;
    // this archive has no blocks, so only re-encode the TOC payload here.
    const Result<std::vector<std::byte>> encoded = encode_toc(toc);
    REQUIRE(encoded.ok());
    REQUIRE(decode_toc(encoded.value()).ok());
}

namespace {

// Pretends to be a codec: "decompression" is the identity.
class IdentityChunkDecoder final : public ChunkDecoder {
public:
    Result<std::vector<std::byte>> decode(uint16_t codec_id, std::span<const std::byte> bitstream,
                                          uint64_t uncompressed_size,
                                          std::span<const CodecInfo> codec_table) const override {
        (void)codec_id;
        (void)codec_table;
        if (bitstream.size() != uncompressed_size) {
            return FormatError::kCodecError;
        }
        return std::vector<std::byte>(bitstream.begin(), bitstream.end());
    }
};

// An archive whose TOC chunk is flagged compressed with a codec frame around
// the plain TOC payload. The format layer must hand the bitstream to the
// decoder instead of rejecting the codec itself.
std::vector<std::byte> make_compressed_toc_archive() {
    Toc toc;
    TocEntry dir;
    dir.type = EntryType::kDir;
    dir.name = text_bytes("d");
    toc.entries.push_back(dir);
    const Result<std::vector<std::byte>> toc_payload = encode_toc(toc);
    REQUIRE(toc_payload.ok());
    const std::vector<std::byte>& plain = toc_payload.value();

    BufferWriter stored;
    stored.u16(kCodecDglz);
    stored.u32(static_cast<uint32_t>(plain.size()));
    stored.bytes(plain);
    const std::vector<std::byte> stored_bytes = stored.take();

    ChunkHeader chunk_header;
    chunk_header.type = kChunkToc;
    chunk_header.version = 1;
    chunk_header.flags = kChfCompressed;
    chunk_header.payload_size = plain.size();
    chunk_header.stored_size = stored_bytes.size();
    chunk_header.crc32c = digamma::util::crc32c(stored_bytes);

    BufferWriter chunk;
    std::array<std::byte, kChunkHeaderSize> chunk_header_bytes{};
    REQUIRE_EQ(encode_chunk_header(chunk_header, chunk_header_bytes), FormatError::kOk);
    chunk.bytes(chunk_header_bytes);
    chunk.bytes(stored_bytes);
    chunk.zeros(static_cast<std::size_t>(pad_to_8(stored_bytes.size())));

    const uint64_t toc_offset = align_up(kFileHeaderSize, kDefaultBlockAlignment);
    const uint64_t footer_offset = toc_offset + chunk.size();
    const uint64_t archive_size = footer_offset + kFooterSize;

    FileHeader file_header;
    file_header.toc_offset = toc_offset;
    file_header.blkx_offset = kNoOffset;
    file_header.pathx_offset = kNoOffset;
    file_header.block_count = 0;
    file_header.entry_count = 1;

    std::vector<std::byte> archive(static_cast<std::size_t>(archive_size), std::byte{0});
    std::array<std::byte, kFileHeaderSize> file_header_bytes{};
    REQUIRE_EQ(encode_file_header(file_header, file_header_bytes), FormatError::kOk);
    for (std::size_t index = 0; index < file_header_bytes.size(); ++index) {
        archive[index] = file_header_bytes[index];
    }
    for (std::size_t index = 0; index < chunk.size(); ++index) {
        archive[static_cast<std::size_t>(toc_offset) + index] = chunk.data()[index];
    }

    Footer footer;
    footer.archive_size = archive_size;
    footer.toc_offset = toc_offset;
    footer.blkx_offset = kNoOffset;
    footer.pathx_offset = kNoOffset;
    footer.toc_size = static_cast<uint32_t>(stored_bytes.size());
    std::array<std::byte, kFooterSize> footer_bytes{};
    REQUIRE_EQ(encode_footer(footer, footer_bytes), FormatError::kOk);
    for (std::size_t index = 0; index < footer_bytes.size(); ++index) {
        archive[static_cast<std::size_t>(footer_offset) + index] = footer_bytes[index];
    }
    return archive;
}

}  // namespace

TEST(format_compressed_toc_is_codec_agnostic) {
    const std::vector<std::byte> archive = make_compressed_toc_archive();

    // The format layer reports the codec frame and never decodes it itself.
    const Result<ChunkData> chunk = read_chunk(archive, 0x1000, true);
    REQUIRE(chunk.ok());
    REQUIRE(chunk.value().codec.has_value());
    REQUIRE_EQ(chunk.value().codec->codec_id, kCodecDglz);
    REQUIRE_EQ(chunk.value().codec->uncompressed_size, chunk.value().header.payload_size);
    REQUIRE(!chunk.value().codec_bitstream().empty());

    // Without a decoder the compressed TOC is unsupported...
    const Result<ArchiveReader> store_only = ArchiveReader::open(archive);
    REQUIRE(!store_only.ok());
    REQUIRE(store_only.error() == FormatError::kUnsupportedCodec);

    // ...but a caller-provided decoder makes it readable. The format layer
    // never links a codec.
    const IdentityChunkDecoder decoder;
    const Result<ArchiveReader> decoded = ArchiveReader::open(archive, decoder);
    REQUIRE(decoded.ok());
    REQUIRE_EQ(decoded.value().toc().entries.size(), std::size_t{1});
    REQUIRE_EQ(text_of(decoded.value().toc().entries[0].name), std::string("d"));
}
