// Negative tests: corrupted or hostile input must be rejected with a status,
// never read out of bounds.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "digamma/format/chunk.hpp"
#include "digamma/format/constants.hpp"
#include "digamma/format/errors.hpp"
#include "digamma/format/file_header.hpp"
#include "digamma/format/footer.hpp"
#include "digamma/format/reader.hpp"
#include "digamma/format/serialize.hpp"
#include "digamma/format/toc.hpp"
#include "digamma/format/writer.hpp"
#include "digamma/util/byte_io.hpp"
#include "format_test_util.hpp"
#include "test.hpp"

using namespace digamma::format;
using namespace format_test;

namespace {

void put_property(BufferWriter& entry, uint64_t pid, std::span<const std::byte> value) {
    entry.varint(pid);
    entry.varint(value.size());
    entry.bytes(value);
}

void put_type(BufferWriter& entry, EntryType type) {
    BufferWriter value;
    value.u8(static_cast<uint8_t>(type));
    put_property(entry, kPropType, value.data());
}

void put_name(BufferWriter& entry, std::string_view name) {
    BufferWriter value;
    value.u8(0);
    value.bytes(text_bytes(name));
    put_property(entry, kPropName, value.data());
}

std::vector<std::byte> toc_payload(const std::vector<std::vector<std::byte>>& entries, uint64_t flags = 0) {
    BufferWriter writer;
    writer.varint(entries.size());
    writer.varint(0);
    writer.i64(0);
    writer.varint(flags);
    for (const std::vector<std::byte>& entry : entries) {
        writer.varint(entry.size());
        writer.bytes(entry);
    }
    return writer.take();
}

}  // namespace

TEST(format_negative_header_bad_magic) {
    std::vector<std::byte> archive = build_empty_archive();
    flip_byte(archive, 0);
    const Result<ArchiveReader> reader = ArchiveReader::open(archive);
    REQUIRE(!reader.ok());
    REQUIRE(reader.error() == FormatError::kBadMagic);
}

TEST(format_negative_header_bad_crc) {
    std::vector<std::byte> archive = build_empty_archive();
    flip_byte(archive, 0x64);  // stored header CRC
    const Result<ArchiveReader> reader = ArchiveReader::open(archive);
    REQUIRE(!reader.ok());
    REQUIRE(reader.error() == FormatError::kBadHeaderCrc);
}

TEST(format_negative_footer_bad_crc) {
    std::vector<std::byte> archive = build_empty_archive();
    flip_byte(archive, archive.size() - 64 + 0x38);
    const Result<FooterLocation> footer = find_footer(archive);
    REQUIRE(!footer.ok());
    REQUIRE(footer.error() == FormatError::kFooterNotFound);
}

TEST(format_negative_footer_truncated) {
    std::vector<std::byte> archive = build_empty_archive();
    archive.resize(archive.size() - 10);
    const Result<FooterLocation> footer = find_footer(archive);
    REQUIRE(!footer.ok());
    REQUIRE(footer.error() == FormatError::kFooterNotFound);
}

TEST(format_negative_footer_archive_size_mismatch) {
    std::vector<std::byte> archive = build_empty_archive();
    const auto footer_span = std::span<std::byte, kFooterSize>(archive.data() + archive.size() - 64, 64);
    Result<Footer> footer = decode_footer(footer_span);
    REQUIRE(footer.ok());
    Footer changed = footer.value();
    changed.archive_size = 999;
    REQUIRE_EQ(encode_footer(changed, footer_span), FormatError::kOk);
    REQUIRE(find_footer(archive).error() == FormatError::kFooterNotFound);
}

TEST(format_negative_footer_offsets_out_of_bounds) {
    std::vector<std::byte> archive = build_empty_archive();
    const auto footer_span = std::span<std::byte, kFooterSize>(archive.data() + archive.size() - 64, 64);
    Result<Footer> footer = decode_footer(footer_span);
    REQUIRE(footer.ok());
    Footer changed = footer.value();
    changed.toc_offset = archive.size() + 10;
    REQUIRE_EQ(encode_footer(changed, footer_span), FormatError::kOk);
    REQUIRE(find_footer(archive).error() == FormatError::kFooterNotFound);
}

TEST(format_negative_toc_chunk_bad_crc) {
    std::vector<std::byte> archive = build_empty_archive();
    flip_byte(archive, 0x1000 + 32);  // inside the TOC payload
    const Result<ArchiveReader> reader = ArchiveReader::open(archive);
    REQUIRE(!reader.ok());
    REQUIRE(reader.error() == FormatError::kBadChunkCrc);
}

TEST(format_negative_unknown_critical_chunk) {
    std::vector<std::byte> archive = build_empty_archive();
    digamma::util::store_u32_le(archive.data() + 0x1000, make_fourcc('X', 'X', 'X', 0x80));
    const Result<ArchiveReader> reader = ArchiveReader::open(archive);
    REQUIRE(!reader.ok());
    REQUIRE(reader.error() == FormatError::kBadChunkType);
}

TEST(format_negative_chunk_nonzero_padding) {
    const std::vector<std::byte> chunk = build_store_chunk(kChunkToc, 1, text_bytes("eleven-byte"));
    std::vector<std::byte> padded = chunk;
    padded.back() = std::byte{1};  // last padding byte
    const Result<ChunkView> view = read_chunk(padded, 0, true);
    REQUIRE(!view.ok());
    REQUIRE(view.error() == FormatError::kNonZeroPadding);
}

TEST(format_negative_toc_unknown_required_pid) {
    BufferWriter entry;
    put_type(entry, EntryType::kDir);
    put_name(entry, "d");
    {
        BufferWriter value;
        value.u8(0);
        put_property(entry, 0x8000, value.data());  // unknown required property
    }
    const std::vector<std::byte> payload = toc_payload({entry.take()});
    const Result<Toc> toc = decode_toc(payload);
    REQUIRE(!toc.ok());
    REQUIRE(toc.error() == FormatError::kBadEntry);
}

TEST(format_negative_toc_parent_forward) {
    Toc toc;
    TocEntry entry;
    entry.type = EntryType::kDir;
    entry.name = text_bytes("a");
    entry.parent = 1;  // points at itself/forward
    toc.entries.push_back(entry);

    const Result<std::vector<std::byte>> payload = encode_toc(toc);
    REQUIRE(payload.ok());  // the writer's local checks do not cover this
    const Result<Toc> decoded = decode_toc(payload.value());
    REQUIRE(!decoded.ok());
    REQUIRE(decoded.error() == FormatError::kBadParent);
}

TEST(format_negative_toc_parent_not_directory) {
    Toc toc;
    TocEntry file;
    file.type = EntryType::kFile;
    file.name = text_bytes("a");
    file.size = 0;
    file.extents = std::vector<Extent>{};
    toc.entries.push_back(file);
    TocEntry child;
    child.type = EntryType::kFile;
    child.name = text_bytes("b");
    child.parent = 0;  // parent is a file, not a directory
    child.size = 0;
    child.extents = std::vector<Extent>{};
    toc.entries.push_back(child);

    const Result<std::vector<std::byte>> payload = encode_toc(toc);
    REQUIRE(payload.ok());
    const Result<Toc> decoded = decode_toc(payload.value());
    REQUIRE(!decoded.ok());
    REQUIRE(decoded.error() == FormatError::kBadParent);
}

TEST(format_negative_toc_duplicate_parent_name) {
    Toc toc;
    TocEntry dir;
    dir.type = EntryType::kDir;
    dir.name = text_bytes("d");
    toc.entries.push_back(dir);
    for (int index = 0; index < 2; ++index) {
        TocEntry file;
        file.type = EntryType::kFile;
        file.name = text_bytes("same");
        file.parent = 0;
        file.size = 0;
        file.extents = std::vector<Extent>{};
        toc.entries.push_back(file);
    }

    const Result<std::vector<std::byte>> payload = encode_toc(toc);
    REQUIRE(payload.ok());
    const Result<Toc> decoded = decode_toc(payload.value());
    REQUIRE(!decoded.ok());
    REQUIRE(decoded.error() == FormatError::kDuplicateEntry);
}

TEST(format_negative_toc_extent_length_zero) {
    BufferWriter fresh;
    put_type(fresh, EntryType::kFile);
    put_name(fresh, "a");
    {
        BufferWriter value;
        value.varint(0);
        put_property(fresh, kPropSize, value.data());
    }
    {
        BufferWriter value;
        value.varint(1);  // count
        value.varint(0);  // block delta
        value.varint(0);  // offset
        value.varint(0);  // length 0: reserved and forbidden
        put_property(fresh, kPropExtents, value.data());
    }
    const std::vector<std::byte> payload = toc_payload({fresh.take()});
    const Result<Toc> toc = decode_toc(payload);
    REQUIRE(!toc.ok());
    REQUIRE(toc.error() == FormatError::kBadExtents);
}

TEST(format_negative_toc_entry_len_past_record) {
    BufferWriter writer;
    writer.varint(1);  // entry count
    writer.varint(0);  // codec count
    writer.i64(0);
    writer.varint(0);
    writer.varint(100);  // entry_len far past the remaining bytes
    writer.u8(1);
    writer.u8(1);
    writer.u8(1);
    const Result<Toc> toc = decode_toc(writer.data());
    REQUIRE(!toc.ok());
    REQUIRE(toc.error() == FormatError::kBadEntry);
}

TEST(format_negative_toc_unknown_required_flag) {
    const std::vector<std::byte> payload = toc_payload({}, 1ull << 6);
    const Result<Toc> toc = decode_toc(payload);
    REQUIRE(!toc.ok());
    REQUIRE(toc.error() == FormatError::kBadToc);
}

TEST(format_negative_toc_codec_bit_mismatch) {
    // codec_count == 0 but TOCF_CODEC_TABLE set.
    const std::vector<std::byte> payload = toc_payload({}, kTocfCodecTable);
    const Result<Toc> toc = decode_toc(payload);
    REQUIRE(!toc.ok());
    REQUIRE(toc.error() == FormatError::kBadToc);
}

TEST(format_negative_toc_non_canonical_varint) {
    const std::vector<std::byte> payload = {std::byte{0x80}, std::byte{0x00}};  // overlong 0
    const Result<Toc> toc = decode_toc(payload);
    REQUIRE(!toc.ok());
    REQUIRE(toc.error() == FormatError::kBadToc);
}

TEST(format_negative_extents_block_out_of_range) {
    Toc toc;
    TocEntry file;
    file.type = EntryType::kFile;
    file.name = text_bytes("a");
    file.size = 10;
    file.extents = std::vector<Extent>{{5, 0, 10}};  // only two blocks exist
    toc.entries.push_back(file);

    const std::array<uint64_t, 2> block_sizes{100, 100};
    REQUIRE(validate_toc_against_blocks(toc, block_sizes) == FormatError::kBadExtents);

    toc.entries[0].extents = std::vector<Extent>{{0, 95, 10}};  // runs past block 0
    REQUIRE(validate_toc_against_blocks(toc, block_sizes) == FormatError::kBadExtents);

    toc.entries[0].extents = std::vector<Extent>{{0, 90, 10}};
    REQUIRE(validate_toc_against_blocks(toc, block_sizes) == FormatError::kOk);
}

TEST(format_version_policy) {
    // The format family is pinned: a different format_version is rejected even
    // when the reader would otherwise understand the layout.
    std::vector<std::byte> archive = build_empty_archive();
    patch_header(archive, [](FileHeader& header) { header.format_version = 7; });
    const Result<ArchiveReader> wrong_family = ArchiveReader::open(archive);
    REQUIRE(!wrong_family.ok());
    REQUIRE(wrong_family.error() == FormatError::kBadVersion);

    // min_reader_version 6 (the current capability) is accepted.
    archive = build_empty_archive();
    REQUIRE(ArchiveReader::open(archive).ok());
    patch_header(archive, [](FileHeader& header) { header.min_reader_version = kReaderCapability; });
    REQUIRE(ArchiveReader::open(archive).ok());

    // min_reader_version 7 needs a newer reader than this one.
    patch_header(archive, [](FileHeader& header) { header.min_reader_version = kReaderCapability + 1; });
    const Result<ArchiveReader> too_new = ArchiveReader::open(archive);
    REQUIRE(!too_new.ok());
    REQUIRE(too_new.error() == FormatError::kBadVersion);
}

TEST(format_negative_required_flag_encrypted) {
    FileHeader header;
    header.flags_required = kHdrfEncrypted;
    std::array<std::byte, kFileHeaderSize> bytes{};
    REQUIRE_EQ(encode_file_header(header, bytes), FormatError::kOk);
    const Result<FileHeader> decoded = decode_file_header(bytes);
    REQUIRE(!decoded.ok());
    REQUIRE(decoded.error() == FormatError::kUnknownRequiredFlag);

    // Any non-zero flags_required is rejected, not only unknown bits.
    std::vector<std::byte> archive = build_empty_archive();
    patch_header(archive, [](FileHeader& patched) { patched.flags_required = kHdrfEncrypted; });
    const Result<ArchiveReader> reader = ArchiveReader::open(archive);
    REQUIRE(!reader.ok());
    REQUIRE(reader.error() == FormatError::kUnknownRequiredFlag);
}

TEST(format_negative_header_footer_offset_mismatch) {
    std::vector<std::byte> archive = build_empty_archive();
    patch_header(archive, [](FileHeader& header) { header.toc_offset = 0x2000; });
    const Result<ArchiveReader> reader = ArchiveReader::open(archive);
    REQUIRE(!reader.ok());
    REQUIRE(reader.error() == FormatError::kOffsetMismatch);
}

TEST(format_negative_header_block_hint_without_footer) {
    std::vector<std::byte> archive = build_empty_archive();
    patch_header(archive, [](FileHeader& header) { header.blkx_offset = 0x2000; });
    const Result<ArchiveReader> reader = ArchiveReader::open(archive);
    REQUIRE(!reader.ok());
    REQUIRE(reader.error() == FormatError::kOffsetMismatch);
}

TEST(format_negative_chunk_bad_class) {
    // Class byte 0x40 is neither ancillary (0x00) nor critical (0x80).
    const std::vector<std::byte> chunk =
        build_store_chunk(make_fourcc('X', 'X', 'X', 0x40), 1, text_bytes("payload"));
    const Result<ChunkView> view = read_chunk(chunk, 0, true);
    REQUIRE(!view.ok());
    REQUIRE(view.error() == FormatError::kBadChunkClass);
}
