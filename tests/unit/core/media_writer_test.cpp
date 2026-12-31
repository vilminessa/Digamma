#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <vector>

#include "digamma/codec/media/media.hpp"
#include "digamma/core/archive.hpp"
#include "digamma/format/reader.hpp"
#include "payload.hpp"
#include "test.hpp"

namespace {

namespace core = digamma::core;
namespace codec = digamma::codec;
namespace format = digamma::format;

class TempDir {
public:
    TempDir() {
        static std::atomic<std::uint64_t> counter{0};
        const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("dgm-media-writer-" + std::to_string(ticks) + "-" +
                 std::to_string(counter.fetch_add(1)));
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

void write_bytes(const std::filesystem::path& path, std::span<const std::byte> bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    REQUIRE(static_cast<bool>(out));
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    REQUIRE(static_cast<bool>(out));
}

std::vector<std::byte> read_bytes(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    const std::vector<char> chars{std::istreambuf_iterator<char>(in),
                                  std::istreambuf_iterator<char>()};
    std::vector<std::byte> bytes(chars.size());
    std::transform(chars.begin(), chars.end(), bytes.begin(),
                   [](char value) { return static_cast<std::byte>(value); });
    return bytes;
}

std::uint32_t crc32(std::span<const std::byte> data) {
    std::uint32_t crc = 0xFFFFFFFFu;
    for (const std::byte byte : data) {
        crc ^= std::to_integer<std::uint8_t>(byte);
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1u) != 0 ? 0xEDB88320u : 0u);
        }
    }
    return ~crc;
}

void append_be32(std::vector<std::byte>& out, std::uint32_t value) {
    out.push_back(static_cast<std::byte>((value >> 24) & 0xFFu));
    out.push_back(static_cast<std::byte>((value >> 16) & 0xFFu));
    out.push_back(static_cast<std::byte>((value >> 8) & 0xFFu));
    out.push_back(static_cast<std::byte>(value & 0xFFu));
}

void append_png_chunk(std::vector<std::byte>& png, std::string_view type,
                      std::span<const std::byte> data) {
    append_be32(png, static_cast<std::uint32_t>(data.size()));
    const std::size_t crc_start = png.size();
    for (const char c : type) {
        png.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(c)));
    }
    png.insert(png.end(), data.begin(), data.end());
    append_be32(png, crc32(std::span<const std::byte>(png).subspan(crc_start)));
}

std::vector<std::byte> tiny_static_png() {
    std::vector<std::byte> png{
        std::byte{0x89}, std::byte{'P'}, std::byte{'N'}, std::byte{'G'},
        std::byte{0x0D}, std::byte{0x0A}, std::byte{0x1A}, std::byte{0x0A}};
    std::vector<std::byte> ihdr;
    append_be32(ihdr, 1);
    append_be32(ihdr, 1);
    ihdr.insert(ihdr.end(), {std::byte{8}, std::byte{6}, std::byte{0}, std::byte{0},
                             std::byte{0}});
    append_png_chunk(png, "IHDR", ihdr);

    constexpr std::array<std::byte, 5> scanline{
        std::byte{0}, std::byte{0x34}, std::byte{0x56}, std::byte{0x78}, std::byte{0xFF}};
    std::vector<std::byte> zlib{std::byte{0x78}, std::byte{0x01}, std::byte{0x01},
                                std::byte{5}, std::byte{0}, std::byte{0xFA}, std::byte{0xFF}};
    zlib.insert(zlib.end(), scanline.begin(), scanline.end());
    std::uint32_t a = 1;
    std::uint32_t b = 0;
    for (const std::byte byte : scanline) {
        a = (a + std::to_integer<std::uint8_t>(byte)) % 65521;
        b = (b + a) % 65521;
    }
    append_be32(zlib, (b << 16) | a);
    append_png_chunk(png, "IDAT", zlib);
    append_png_chunk(png, "IEND", {});
    return png;
}

std::vector<std::byte> rgb16_static_png(std::uint32_t width, std::uint32_t height,
                                        bool varied_pixels) {
    std::vector<std::byte> png{
        std::byte{0x89}, std::byte{'P'}, std::byte{'N'}, std::byte{'G'},
        std::byte{0x0D}, std::byte{0x0A}, std::byte{0x1A}, std::byte{0x0A}};
    std::vector<std::byte> ihdr;
    append_be32(ihdr, width);
    append_be32(ihdr, height);
    ihdr.insert(ihdr.end(), {std::byte{16}, std::byte{2}, std::byte{0}, std::byte{0},
                             std::byte{0}});
    append_png_chunk(png, "IHDR", ihdr);

    std::vector<std::byte> raw;
    raw.reserve(static_cast<std::size_t>(height) *
                (static_cast<std::size_t>(width) * 6 + 1));
    for (std::uint32_t y = 0; y < height; ++y) {
        raw.push_back(std::byte{0});
        for (std::uint32_t x = 0; x < width; ++x) {
            const std::uint8_t r_high =
                static_cast<std::uint8_t>(varied_pixels ? 0x10 + (x / 512) : 0);
            const std::uint8_t g_high =
                static_cast<std::uint8_t>(varied_pixels ? 0x50 + (x / 256) : 0);
            const std::uint8_t b_high =
                static_cast<std::uint8_t>(varied_pixels ? 0x90 + (x / 128) : 0);
            const std::uint8_t r_low =
                static_cast<std::uint8_t>(varied_pixels ? x + y : 0);
            const std::uint8_t g_low =
                static_cast<std::uint8_t>(varied_pixels ? x * 3 + y * 5 : 0);
            const std::uint8_t b_low =
                static_cast<std::uint8_t>(varied_pixels ? x * 7 + y * 11 : 0);
            for (const std::uint8_t value :
                 {r_high, r_low, g_high, g_low, b_high, b_low}) {
                raw.push_back(static_cast<std::byte>(value));
            }
        }
    }

    std::vector<std::byte> zlib{std::byte{0x78}, std::byte{0x01}};
    std::uint32_t a = 1;
    std::uint32_t b = 0;
    for (std::size_t offset = 0; offset < raw.size();) {
        const std::size_t count = std::min<std::size_t>(65535, raw.size() - offset);
        const bool final = offset + count == raw.size();
        const std::uint16_t length = static_cast<std::uint16_t>(count);
        const std::uint16_t inverse = static_cast<std::uint16_t>(~length);
        zlib.push_back(static_cast<std::byte>(final ? 1 : 0));
        zlib.push_back(static_cast<std::byte>(length & 0xFFu));
        zlib.push_back(static_cast<std::byte>((length >> 8) & 0xFFu));
        zlib.push_back(static_cast<std::byte>(inverse & 0xFFu));
        zlib.push_back(static_cast<std::byte>((inverse >> 8) & 0xFFu));
        zlib.insert(zlib.end(), raw.begin() + static_cast<std::ptrdiff_t>(offset),
                    raw.begin() + static_cast<std::ptrdiff_t>(offset + count));
        for (std::size_t i = offset; i < offset + count; ++i) {
            a = (a + std::to_integer<std::uint8_t>(raw[i])) % 65521;
            b = (b + a) % 65521;
        }
        offset += count;
    }
    append_be32(zlib, (b << 16) | a);
    append_png_chunk(png, "IDAT", zlib);
    append_png_chunk(png, "IEND", {});
    return png;
}

std::uint64_t extent_size(const digamma::format::TocEntry& entry) {
    std::uint64_t total = 0;
    for (const digamma::format::Extent& extent : *entry.extents) {
        total += extent.length;
    }
    return total;
}

}  // namespace

TEST(media_writer_explicit_mixed_files_preserves_extents_checksums_and_bytes) {
    TempDir temp;
    const auto text_path = temp.path() / "a.txt";
    const auto binary_path = temp.path() / "b.bin";
    const auto png_path = temp.path() / "c.png";
    const std::string text(512 * 1024, 'm');
    std::vector<std::byte> binary(91 * 1024);
    std::uint32_t state = 0x13579BDFu;
    for (std::byte& byte : binary) {
        state = state * 1664525u + 1013904223u;
        byte = static_cast<std::byte>(state >> 24);
    }
    const std::vector<std::byte> png = tiny_static_png();
    {
        std::ofstream out(text_path, std::ios::binary | std::ios::trunc);
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
    }
    write_bytes(binary_path, binary);
    write_bytes(png_path, png);

    const std::array<std::filesystem::path, 3> items{text_path, binary_path, png_path};
    core::AddOptions options;
    options.codec = codec::media::kCodecMedia;
    options.block_size = 256u * 1024u;
    options.threads = 4;
    const std::filesystem::path archive = temp.path() / "mixed.v6";
    REQUIRE(core::create_archive(archive, items, options).ok());

    const core::Result<core::ArchiveInfo> info = core::inspect_archive(archive);
    REQUIRE(info.ok());
    REQUIRE_EQ(info.value().format_version, std::uint16_t{6});
    REQUIRE_EQ(info.value().min_reader_version, std::uint16_t{7});
    REQUIRE(std::any_of(info.value().codecs.begin(), info.value().codecs.end(),
                        [](const core::CodecSummary& codec) {
                            return codec.codec_id == codec::media::kCodecMedia;
                        }));
    REQUIRE(core::test_archive(archive).ok());

    const format::Result<format::ArchiveReader> opened = format::ArchiveReader::open_file(archive);
    REQUIRE(opened.ok());
    const format::ArchiveReader& reader = opened.value();
    REQUIRE_EQ(reader.toc().entries.size(), std::size_t{3});
    REQUIRE_EQ(reader.blocks().size(), info.value().block_count);

    bool saw_media_recipe0 = false;
    bool saw_png_extent = false;
    const std::vector<std::byte> png_name{
        std::byte{'c'}, std::byte{'.'}, std::byte{'p'}, std::byte{'n'}, std::byte{'g'}};
    for (const format::TocEntry& entry : reader.toc().entries) {
        REQUIRE(entry.extents.has_value());
        REQUIRE(entry.size.has_value());
        REQUIRE_EQ(extent_size(entry), *entry.size);
        if (entry.name == png_name) {
            REQUIRE_EQ(*entry.size, png.size());
            REQUIRE_EQ(entry.extents->size(), std::size_t{1});
            const format::Extent& extent = entry.extents->front();
            REQUIRE_EQ(extent.offset_in_block, std::uint64_t{0});
            REQUIRE_EQ(reader.blocks()[static_cast<std::size_t>(extent.block)].index.uncompressed_size,
                       static_cast<std::uint32_t>(png.size()));
            // The PNG planned range occupies a dedicated block rather than
            // being combined with either adjacent ordinary file.
            saw_png_extent = true;
        }
    }
    REQUIRE(saw_png_extent);

    for (std::size_t index = 0; index < reader.blocks().size(); ++index) {
        const format::BlockInfo& block = reader.blocks()[index];
        REQUIRE(block.index.uncompressed_size <= options.block_size);
        if (block.index.codec_id != codec::media::kCodecMedia) {
            continue;
        }
        const format::Result<std::vector<std::byte>> payload = reader.read_block_payload(index);
        REQUIRE(payload.ok());
        codec::media::detail::PayloadLayoutV2 layout;
        REQUIRE_EQ(codec::media::detail::parse_layout_v2(
                       payload.value(), block.index.uncompressed_size, layout),
                   codec::Status::kOk);
        REQUIRE_EQ(layout.entries.size(), std::size_t{1});
        if (layout.entries[0].recipe_id == codec::media::kRecipeDglz2) {
            saw_media_recipe0 = true;
        }
    }
    REQUIRE(saw_media_recipe0);

    core::ExtractOptions extract;
    extract.out_dir = temp.path() / "out";
    extract.threads = 4;
    REQUIRE(core::extract_archive(archive, extract).ok());
    REQUIRE_EQ(read_bytes(extract.out_dir / "a.txt"),
               std::vector<std::byte>(reinterpret_cast<const std::byte*>(text.data()),
                                      reinterpret_cast<const std::byte*>(text.data() + text.size())));
    REQUIRE_EQ(read_bytes(extract.out_dir / "b.bin"), binary);
    REQUIRE_EQ(read_bytes(extract.out_dir / "c.png"), png);
}

TEST(media_writer_uses_version_6_min_reader_when_no_media_block_is_committed) {
    TempDir temp;
    const auto source = temp.path() / "small.txt";
    {
        std::ofstream out(source, std::ios::binary | std::ios::trunc);
        out << "tiny";
    }
    const std::array<std::filesystem::path, 1> items{source};
    core::AddOptions options;
    options.codec = codec::media::kCodecMedia;
    const auto archive = temp.path() / "store-only-media.v6";
    REQUIRE(core::create_archive(archive, items, options).ok());

    const core::Result<core::ArchiveInfo> info = core::inspect_archive(archive);
    REQUIRE(info.ok());
    REQUIRE_EQ(info.value().min_reader_version, std::uint16_t{6});
    REQUIRE(info.value().codecs.empty());

    options.compression = core::Compression::kStore;
    const auto forced_store = temp.path() / "forced-store.v6";
    REQUIRE(core::create_archive(forced_store, items, options).ok());
    const core::Result<core::ArchiveInfo> forced_info = core::inspect_archive(forced_store);
    REQUIRE(forced_info.ok());
    REQUIRE_EQ(forced_info.value().min_reader_version, std::uint16_t{6});
    REQUIRE(forced_info.value().codecs.empty());
}

TEST(media_writer_tracks_committed_schema2_as_reader_revision_8) {
    TempDir temp;
    const auto source = temp.path() / "rgb16.png";
    const std::vector<std::byte> png = rgb16_static_png(256, 128, true);
    write_bytes(source, png);
    const std::array<std::filesystem::path, 1> items{source};
    core::AddOptions options;
    options.codec = codec::media::kCodecMedia;
    options.block_size = 1u << 20;
    options.compression = core::Compression::kMax;
    options.threads = 1;
    const auto archive = temp.path() / "schema2.v6";
    REQUIRE(core::create_archive(archive, items, options).ok());

    const core::Result<core::ArchiveInfo> info = core::inspect_archive(archive);
    REQUIRE(info.ok());
    REQUIRE_EQ(info.value().min_reader_version, std::uint16_t{8});
    const format::Result<format::ArchiveReader> opened = format::ArchiveReader::open_file(archive);
    REQUIRE(opened.ok());
    codec::media::Config max_config;
    max_config.inner.max = true;
    std::vector<std::byte> expected_params;
    REQUIRE_EQ(codec::media::encode_params(codec::media::params_of(max_config), expected_params),
               codec::Status::kOk);
    const auto media_codec = std::find_if(
        opened.value().toc().codecs.begin(), opened.value().toc().codecs.end(),
        [](const format::CodecInfo& entry) {
            return entry.codec_id == codec::media::kCodecMedia;
        });
    REQUIRE(media_codec != opened.value().toc().codecs.end());
    REQUIRE_EQ(media_codec->params, expected_params);

    bool saw_schema2 = false;
    for (std::size_t index = 0; index < opened.value().blocks().size(); ++index) {
        const format::BlockInfo& block = opened.value().blocks()[index];
        if (block.index.codec_id != codec::media::kCodecMedia ||
            (block.index.flags & format::kBlkfCompressed) == 0) {
            continue;
        }
        const auto payload = opened.value().read_block_payload(index);
        REQUIRE(payload.ok());
        codec::media::detail::PayloadLayoutV2 layout;
        REQUIRE_EQ(codec::media::detail::parse_layout_v2(
                       payload.value(), block.index.uncompressed_size, layout),
                   codec::Status::kOk);
        if (layout.entries[0].recipe_id ==
                codec::media::detail::kRecipePngStoredDeflate &&
            layout.entries[0].recipe_header.size() >= 6 &&
            layout.entries[0].recipe_header[4] == std::byte{2} &&
            layout.entries[0].recipe_header[5] == std::byte{1}) {
            saw_schema2 = true;
        }
    }
    REQUIRE(saw_schema2);
    REQUIRE(core::test_archive(archive).ok());
    core::ExtractOptions extract;
    extract.out_dir = temp.path() / "extract";
    extract.threads = 1;
    REQUIRE(core::extract_archive(archive, extract).ok());
    REQUIRE_EQ(read_bytes(extract.out_dir / source.filename()), png);
}

TEST(media_writer_recipe0_fallback_does_not_claim_schema2_capability) {
    TempDir temp;
    const auto source = temp.path() / "flat-rgb16.png";
    const std::vector<std::byte> png = rgb16_static_png(128, 64, false);
    write_bytes(source, png);
    const std::array<std::filesystem::path, 1> items{source};
    core::AddOptions options;
    options.codec = codec::media::kCodecMedia;
    options.compression = core::Compression::kMax;
    options.threads = 1;
    const auto archive = temp.path() / "recipe0.v6";
    REQUIRE(core::create_archive(archive, items, options).ok());

    const core::Result<core::ArchiveInfo> info = core::inspect_archive(archive);
    REQUIRE(info.ok());
    REQUIRE_EQ(info.value().min_reader_version, std::uint16_t{7});
    const format::Result<format::ArchiveReader> opened = format::ArchiveReader::open_file(archive);
    REQUIRE(opened.ok());
    bool saw_compressed_media = false;
    for (std::size_t index = 0; index < opened.value().blocks().size(); ++index) {
        const format::BlockInfo& block = opened.value().blocks()[index];
        if (block.index.codec_id != codec::media::kCodecMedia ||
            (block.index.flags & format::kBlkfCompressed) == 0) {
            continue;
        }
        saw_compressed_media = true;
        const auto payload = opened.value().read_block_payload(index);
        REQUIRE(payload.ok());
        codec::media::detail::PayloadLayoutV2 layout;
        REQUIRE_EQ(codec::media::detail::parse_layout_v2(
                       payload.value(), block.index.uncompressed_size, layout),
                   codec::Status::kOk);
        REQUIRE_EQ(layout.entries[0].recipe_id, codec::media::kRecipeDglz2);
    }
    REQUIRE(saw_compressed_media);
}

TEST(default_writer_uses_dglz2_and_reader_6) {
    TempDir temp;
    const auto source = temp.path() / "default.txt";
    {
        std::ofstream out(source, std::ios::binary | std::ios::trunc);
        out << std::string(256 * 1024, 'd');
    }
    const std::array<std::filesystem::path, 1> items{source};
    const auto archive = temp.path() / "default.v6";
    REQUIRE(core::create_archive(archive, items).ok());
    const core::Result<core::ArchiveInfo> info = core::inspect_archive(archive);
    REQUIRE(info.ok());
    // The merged default is DGLZ2 (0x11); no MEDIA block is committed, so the
    // baseline reader requirement (6) is unchanged.
    REQUIRE_EQ(info.value().min_reader_version, std::uint16_t{6});
    REQUIRE(std::any_of(info.value().codecs.begin(), info.value().codecs.end(),
                        [](const core::CodecSummary& codec) {
                            return codec.codec_id == format::kCodecDglz2;
                        }));
}
