#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "digamma/codec/media/media.hpp"
#include "digamma/core/archive.hpp"
#include "digamma/format/constants.hpp"
#include "digamma/format/reader.hpp"
#include "payload.hpp"

namespace {

constexpr std::uint32_t kRequestedBlockSize = 64u * 1024u * 1024u;
constexpr std::uint64_t kMaxPngBlockSize = 256ULL * 1024 * 1024;

int fail(const std::string& message) {
    std::cerr << "media PNG archive slow test: " << message << '\n';
    return 1;
}

class WorkDirectory {
public:
    explicit WorkDirectory(const std::filesystem::path& parent) {
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = parent / (".digamma-media-png2-" + std::to_string(nonce));
        std::filesystem::create_directories(path_);
    }
    ~WorkDirectory() {
        if (!path_.empty()) {
            std::error_code ignored;
            std::filesystem::remove_all(path_, ignored);
        }
    }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

bool exact_file_compare(const std::filesystem::path& left,
                        const std::filesystem::path& right) {
    if (std::filesystem::file_size(left) != std::filesystem::file_size(right)) {
        return false;
    }
    std::ifstream a(left, std::ios::binary);
    std::ifstream b(right, std::ios::binary);
    if (!a || !b) {
        return false;
    }
    std::array<char, 64 * 1024> a_buffer{};
    std::array<char, 64 * 1024> b_buffer{};
    for (;;) {
        a.read(a_buffer.data(), static_cast<std::streamsize>(a_buffer.size()));
        b.read(b_buffer.data(), static_cast<std::streamsize>(b_buffer.size()));
        const std::streamsize a_size = a.gcount();
        const std::streamsize b_size = b.gcount();
        if (a_size != b_size ||
            !std::equal(a_buffer.begin(),
                        a_buffer.begin() + static_cast<std::ptrdiff_t>(a_size),
                        b_buffer.begin())) {
            return false;
        }
        if (a_size == 0) {
            return a.eof() && b.eof();
        }
        if ((!a && !a.eof()) || (!b && !b.eof())) {
            return false;
        }
    }
}

}  // namespace

int main(int argc, char** argv) try {
    if (argc != 3 && argc != 4) {
        return fail("usage: digamma_media_png2_slow <source.png> <reconstructed.png> "
                    "[saved-archive.v6]");
    }
    const std::filesystem::path source_path = argv[1];
    const std::filesystem::path output_path = argv[2];
    const std::uint64_t source_size = std::filesystem::file_size(source_path);
    const std::filesystem::path parent =
        output_path.has_parent_path() ? output_path.parent_path() : std::filesystem::current_path();
    WorkDirectory work(parent);
    const std::filesystem::path archive_path = work.path() / "png.v6";
    const std::filesystem::path extract_dir = work.path() / "extract";

    digamma::core::AddOptions add;
    add.codec = digamma::codec::media::kCodecMedia;
    add.block_size = kRequestedBlockSize;
    add.compression = digamma::core::Compression::kMax;
    add.threads = 1;
    const std::array<std::filesystem::path, 1> items{source_path};
    const digamma::core::Result<void> created =
        digamma::core::create_archive(archive_path, items, add);
    if (!created) {
        return fail("create_archive failed: " + created.message());
    }

    const auto opened = digamma::format::ArchiveReader::open_file(archive_path);
    if (!opened) {
        return fail("format reader rejected the produced archive");
    }
    const digamma::format::ArchiveReader& reader = opened.value();
    if (reader.header().format_version != 6) {
        return fail("MEDIA PNG archive did not advertise format 6");
    }
    if (reader.toc().entries.size() != 1 || !reader.toc().entries[0].size ||
        *reader.toc().entries[0].size != source_size ||
        !reader.toc().entries[0].extents) {
        return fail("archive TOC does not describe the complete PNG source");
    }

    const auto& extents = *reader.toc().entries[0].extents;
    if (extents.empty() || (source_size > kMaxPngBlockSize && extents.size() < 2)) {
        return fail("PNG source was not split into the required bounded ranges");
    }
    std::uint64_t covered = 0;
    std::uint32_t max_block = 0;
    std::uint32_t recipe0_count = 0;
    std::uint32_t schema1_count = 0;
    std::uint32_t schema2_count = 0;
    std::vector<std::uint32_t> block_sizes;
    std::vector<std::uint32_t> payload_sizes;
    std::vector<std::string> recipes;
    block_sizes.reserve(extents.size());
    payload_sizes.reserve(extents.size());
    recipes.reserve(extents.size());
    for (std::size_t range_index = 0; range_index < extents.size(); ++range_index) {
        const digamma::format::Extent& extent = extents[range_index];
        if (extent.block >= reader.blocks().size() || extent.offset_in_block != 0 ||
            extent.length > kRequestedBlockSize || extent.length > kMaxPngBlockSize) {
            return fail("PNG extent exceeded the requested target or 256 MiB cap");
        }
        const digamma::format::BlockInfo& block =
            reader.blocks()[static_cast<std::size_t>(extent.block)];
        max_block = std::max(max_block, block.index.uncompressed_size);
        block_sizes.push_back(block.index.uncompressed_size);
        if (block.index.uncompressed_size != extent.length ||
            block.index.codec_id != digamma::codec::media::kCodecMedia ||
            (block.index.flags & digamma::format::kBlkfCompressed) == 0) {
            return fail("a planned PNG range was not committed as a compressed MEDIA block");
        }
        const auto payload = reader.read_block_payload(extent.block);
        if (!payload) {
            return fail("cannot read a MEDIA PNG block payload");
        }
        payload_sizes.push_back(static_cast<std::uint32_t>(payload.value().size()));
        digamma::codec::media::detail::PayloadLayoutV2 layout;
        if (digamma::codec::media::detail::parse_layout_v2(
                payload.value(), block.index.uncompressed_size, layout) !=
                digamma::codec::Status::kOk ||
            layout.entries.size() != 1) {
            return fail("cannot parse MEDIA v2 payload for PNG range " +
                        std::to_string(range_index));
        }
        if (layout.entries[0].recipe_id ==
            digamma::codec::media::detail::kRecipePngStoredDeflate) {
            const auto& header = layout.entries[0].recipe_header;
            if (header.size() < 5 || header[0] != std::byte{'M'} ||
                header[1] != std::byte{'2'} || header[2] != std::byte{'P'} ||
                header[3] != std::byte{'N'}) {
                return fail("recipe 1 range has an invalid M2PN header");
            }
            if (header[4] == std::byte{2}) {
                if (header.size() < 6 || header[5] != std::byte{1}) {
                    return fail("recipe 1 range has an unsupported schema-2 layout");
                }
                ++schema2_count;
                recipes.push_back("recipe1/schema2");
            } else if (header[4] == std::byte{1}) {
                ++schema1_count;
                recipes.push_back("recipe1/schema1");
            } else {
                return fail("recipe 1 range has an unsupported M2PN schema");
            }
        } else if (layout.entries[0].recipe_id ==
                   digamma::codec::media::kRecipeDglz2) {
            ++recipe0_count;
            recipes.push_back("recipe0");
        }
        covered += extent.length;
    }
    if (covered != source_size || max_block > kRequestedBlockSize ||
        max_block > kMaxPngBlockSize || extents.size() != reader.blocks().size() ||
        recipe0_count + schema1_count + schema2_count != extents.size()) {
        return fail("MEDIA ranges do not exactly partition the source within limits");
    }
    if (schema2_count == 0) {
        return fail("no PNG range selected the profitable M2PN schema-2 recipe");
    }
    if (reader.header().min_reader_version != 8) {
        return fail("committed schema-2 MEDIA did not require reader revision 8");
    }

    const digamma::core::Result<void> tested = digamma::core::test_archive(archive_path);
    if (!tested) {
        return fail("core test_archive failed: " + tested.message());
    }
    digamma::core::ExtractOptions extract;
    extract.out_dir = extract_dir;
    extract.threads = 1;
    const digamma::core::Result<void> extracted =
        digamma::core::extract_archive(archive_path, extract);
    if (!extracted) {
        return fail("extract_archive failed: " + extracted.message());
    }
    const std::filesystem::path restored = extract_dir / source_path.filename();
    if (!std::filesystem::exists(restored) || !exact_file_compare(source_path, restored)) {
        return fail("archive extraction is not byte-for-byte identical to the PNG source");
    }
    std::error_code copy_error;
    std::filesystem::copy_file(restored, output_path,
                               std::filesystem::copy_options::overwrite_existing, copy_error);
    if (copy_error) {
        return fail("cannot publish reconstructed output: " + copy_error.message());
    }
    if (argc == 4) {
        std::error_code archive_copy_error;
        std::filesystem::copy_file(archive_path, argv[3],
                                   std::filesystem::copy_options::overwrite_existing,
                                   archive_copy_error);
        if (archive_copy_error) {
            return fail("cannot publish archive for CLI verification: " +
                        archive_copy_error.message());
        }
    }

    std::cout << "archive MEDIA PNG ranges=" << extents.size()
              << " source=" << source_size << " block_sizes=";
    for (std::size_t index = 0; index < block_sizes.size(); ++index) {
        if (index != 0) {
            std::cout << ',';
        }
        std::cout << block_sizes[index];
    }
    std::cout << " max_block=" << max_block << " payload_sizes=";
    for (std::size_t index = 0; index < payload_sizes.size(); ++index) {
        if (index != 0) {
            std::cout << ',';
        }
        std::cout << payload_sizes[index];
    }
    std::cout << " recipes=";
    for (std::size_t index = 0; index < recipes.size(); ++index) {
        if (index != 0) {
            std::cout << ',';
        }
        std::cout << recipes[index];
    }
    std::cout << " archive_bytes=" << std::filesystem::file_size(archive_path)
              << " recipe0=" << recipe0_count << " schema1=" << schema1_count
              << " schema2=" << schema2_count << " target=" << kRequestedBlockSize
              << " min_reader=" << reader.header().min_reader_version
              << " exact_extract=verified\n";
    return 0;
} catch (const std::exception& error) {
    return fail(std::string("exception: ") + error.what());
}
