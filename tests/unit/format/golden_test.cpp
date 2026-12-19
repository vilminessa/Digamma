// Golden vectors from the .v6 specification. Every expected byte string here
// is copied verbatim from the normative document.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/format/chunk.hpp"
#include "digamma/format/constants.hpp"
#include "digamma/format/file_header.hpp"
#include "digamma/format/footer.hpp"
#include "digamma/format/reader.hpp"
#include "digamma/format/toc.hpp"
#include "digamma/format/writer.hpp"
#include "digamma/util/crc32c.hpp"
#include "format_test_util.hpp"
#include "test.hpp"

using namespace digamma::format;
using namespace format_test;

namespace {

constexpr std::string_view kGoldenHeaderHex =
    "D7 44 47 4D 0D 0A 1A 06 06 00 06 00 80 00 00 00 "
    "00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 "
    "00 10 00 00 00 00 00 00 FF FF FF FF FF FF FF FF "
    "FF FF FF FF FF FF FF FF 00 00 00 00 00 00 00 00 "
    "00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 "
    "00 00 00 00 00 00 00 00 00 10 00 00 00 00 40 00 "
    "00 00 01 00 5B 86 52 6F 00 00 00 00 00 00 00 00 "
    "00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00";

constexpr std::string_view kGoldenTocChunkHeaderHex =
    "54 4F 43 80 01 00 00 00 0B 00 00 00 00 00 00 00 "
    "0B 00 00 00 00 00 00 00 F8 B6 D1 AA 00 00 00 00";

constexpr std::string_view kGoldenFooterHex =
    "D7 44 47 4D 45 4E 44 06 70 10 00 00 00 00 00 00 "
    "00 10 00 00 00 00 00 00 FF FF FF FF FF FF FF FF "
    "FF FF FF FF FF FF FF FF 0B 00 00 00 00 00 00 00 "
    "00 00 00 00 00 00 00 00 2F C3 A7 B9 00 00 00 00";

constexpr std::string_view kGoldenTwoEntryTocHex =
    "02 00 00 00 00 00 00 00 00 00 00 07 01 01 01 02 "
    "02 00 64 14 01 01 00 02 06 00 66 2E 74 78 74 03 "
    "01 00 09 01 00 0A 01 00";

}  // namespace

TEST(format_crc32c_check_value) {
    const auto digits = text_bytes("123456789");
    REQUIRE_EQ(digamma::util::crc32c(digits), uint32_t{0xE3069283});
}

TEST(format_golden_empty_archive) {
    const std::vector<std::byte> archive = build_empty_archive();
    REQUIRE_EQ(archive.size(), std::size_t{4208});  // 0x1070
    const std::span<const std::byte> bytes(archive);

    const std::vector<std::byte> expected_header = hex_bytes(kGoldenHeaderHex);
    REQUIRE_EQ(expected_header.size(), std::size_t{128});
    REQUIRE_EQ(hex_text(bytes.first(128)), hex_text(expected_header));

    // Zero padding from the end of the header up to block_alignment.
    for (std::size_t index = 128; index < 0x1000; ++index) {
        REQUIRE_EQ(archive[index], std::byte{0});
    }

    // TOC chunk: 32-byte header, 11-byte payload, 5 bytes padding.
    const std::vector<std::byte> expected_toc_header = hex_bytes(kGoldenTocChunkHeaderHex);
    REQUIRE_EQ(expected_toc_header.size(), std::size_t{32});
    REQUIRE_EQ(hex_text(bytes.subspan(0x1000, 32)), hex_text(expected_toc_header));
    for (std::size_t index = 0x1000 + 32; index < 0x1000 + 48; ++index) {
        REQUIRE_EQ(archive[index], std::byte{0});
    }

    // Footer occupies the last 64 bytes.
    const std::vector<std::byte> expected_footer = hex_bytes(kGoldenFooterHex);
    REQUIRE_EQ(expected_footer.size(), std::size_t{64});
    REQUIRE_EQ(hex_text(bytes.subspan(4208 - 64, 64)), hex_text(expected_footer));

    // CRC values stated by the specification.
    REQUIRE_EQ(digamma::util::crc32c(bytes.first(0x64)), uint32_t{0x6F52865B});
    REQUIRE_EQ(digamma::util::crc32c(bytes.subspan(0x1000 + 32, 11)), uint32_t{0xAAD1B6F8});
    REQUIRE_EQ(digamma::util::crc32c(bytes.subspan(4208 - 64, 0x38)), uint32_t{0xB9A7C32F});
}

TEST(format_golden_empty_archive_roundtrip) {
    const std::vector<std::byte> archive = build_empty_archive();
    const Result<ArchiveReader> reader = ArchiveReader::open(archive);
    REQUIRE(reader.ok());
    REQUIRE_EQ(reader.value().toc().entries.size(), std::size_t{0});
    REQUIRE_EQ(reader.value().toc().codecs.size(), std::size_t{0});
    REQUIRE_EQ(reader.value().block_count(), uint64_t{0});
    REQUIRE(!reader.value().has_pathx());
    REQUIRE(!reader.value().has_meta());
    REQUIRE_EQ(reader.value().footer().toc_offset, uint64_t{0x1000});
    REQUIRE_EQ(reader.value().footer().toc_size, uint32_t{11});
    REQUIRE_EQ(reader.value().footer().blkx_offset, kNoOffset);
    REQUIRE_EQ(reader.value().footer().pathx_offset, kNoOffset);
    REQUIRE_EQ(reader.value().footer().archive_size, uint64_t{4208});
    REQUIRE_EQ(reader.value().header().block_alignment, uint32_t{4096});
    REQUIRE_EQ(reader.value().header().default_block_size, uint32_t{4u * 1024u * 1024u});
}

TEST(format_golden_toc_two_entries) {
    const std::vector<std::byte> payload = hex_bytes(kGoldenTwoEntryTocHex);
    REQUIRE_EQ(payload.size(), std::size_t{40});

    const Result<Toc> decoded = decode_toc(payload);
    REQUIRE(decoded.ok());
    const Toc& toc = decoded.value();
    REQUIRE_EQ(toc.entries.size(), std::size_t{2});
    REQUIRE_EQ(toc.codecs.size(), std::size_t{0});
    REQUIRE_EQ(toc.time_base, int64_t{0});
    REQUIRE_EQ(toc.toc_flags, uint64_t{0});

    REQUIRE(toc.entries[0].type == EntryType::kDir);
    REQUIRE_EQ(text_of(toc.entries[0].name), std::string("d"));

    REQUIRE(toc.entries[1].type == EntryType::kFile);
    REQUIRE_EQ(text_of(toc.entries[1].name), std::string("f.txt"));
    REQUIRE(toc.entries[1].parent.has_value());
    REQUIRE_EQ(*toc.entries[1].parent, uint64_t{0});
    REQUIRE(toc.entries[1].size.has_value());
    REQUIRE_EQ(*toc.entries[1].size, uint64_t{0});
    REQUIRE(toc.entries[1].extents.has_value());
    REQUIRE(toc.entries[1].extents->empty());

    // Encoding the decoded model reproduces the exact golden bytes.
    const Result<std::vector<std::byte>> encoded = encode_toc(toc);
    REQUIRE(encoded.ok());
    REQUIRE_EQ(hex_text(encoded.value()), hex_text(payload));

    // Chunk header and payload CRC from the spec.
    REQUIRE_EQ(digamma::util::crc32c(payload), uint32_t{0x3FCD0B9F});
    const std::vector<std::byte> chunk = build_store_chunk(kChunkToc, 1, payload);
    REQUIRE_EQ(hex_text(std::span<const std::byte>(chunk).first(32)),
               std::string("544f438001000000280000000000000028000000000000009f0bcd3f00000000"));
    REQUIRE_EQ(chunk.size(), std::size_t{32 + 40});  // 40 is already a multiple of 8
}

TEST(format_golden_header_fields) {
    const std::vector<std::byte> archive = build_empty_archive();
    const std::span<const std::byte, 128> header_bytes(archive.data(), 128);
    const Result<FileHeader> header = decode_file_header(header_bytes);
    REQUIRE(header.ok());
    REQUIRE_EQ(header.value().format_version, uint16_t{6});
    REQUIRE_EQ(header.value().min_reader_version, uint16_t{6});
    REQUIRE_EQ(header.value().header_size, uint32_t{128});
    REQUIRE_EQ(header.value().flags_required, uint64_t{0});
    REQUIRE_EQ(header.value().flags_optional, uint64_t{0});
    REQUIRE_EQ(header.value().toc_offset, uint64_t{0x1000});
    REQUIRE_EQ(header.value().blkx_offset, kNoOffset);
    REQUIRE_EQ(header.value().pathx_offset, kNoOffset);
    REQUIRE_EQ(header.value().creator_version, uint32_t{0x00010000});

    const std::span<const std::byte, 64> footer_bytes(archive.data() + archive.size() - 64, 64);
    const Result<Footer> footer = decode_footer(footer_bytes);
    REQUIRE(footer.ok());
    REQUIRE_EQ(footer.value().archive_size, uint64_t{4208});
    REQUIRE_EQ(footer.value().toc_offset, uint64_t{0x1000});
    REQUIRE_EQ(footer.value().blkx_offset, kNoOffset);
    REQUIRE_EQ(footer.value().pathx_offset, kNoOffset);
    REQUIRE_EQ(footer.value().toc_size, uint32_t{11});
    REQUIRE_EQ(footer.value().flags, uint32_t{0});
}
