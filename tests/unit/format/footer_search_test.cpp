// Footer search: scanning from the end, rejecting invalid candidates.

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "digamma/format/constants.hpp"
#include "digamma/format/footer.hpp"
#include "format_test_util.hpp"
#include "test.hpp"

using namespace digamma::format;
using namespace format_test;

namespace {

constexpr std::size_t kFooterSizeBytes = 64;

std::array<std::byte, kFooterSizeBytes> make_footer_bytes(const Footer& footer) {
    std::array<std::byte, kFooterSizeBytes> bytes{};
    REQUIRE_EQ(encode_footer(footer, bytes), FormatError::kOk);
    return bytes;
}

Footer make_footer(uint64_t archive_size) {
    Footer footer;
    footer.archive_size = archive_size;
    footer.toc_offset = 0;
    footer.toc_size = 0;
    footer.blkx_offset = kNoOffset;
    footer.pathx_offset = kNoOffset;
    return footer;
}

}  // namespace

TEST(format_footer_search_skips_garbage) {
    std::vector<std::byte> buffer(101, std::byte{0x5A});  // garbage, not 8-aligned
    // A decoy magic that must be rejected (bad CRC / wrong size).
    for (std::size_t index = 0; index < kMagic2.size(); ++index) {
        buffer[7 + index] = kMagic2[index];
    }
    const std::array<std::byte, kFooterSizeBytes> footer = make_footer_bytes(make_footer(101 + kFooterSizeBytes));
    buffer.insert(buffer.end(), footer.begin(), footer.end());

    const Result<FooterLocation> found = find_footer(buffer);
    REQUIRE(found.ok());
    REQUIRE_EQ(found.value().offset, uint64_t{101});
    REQUIRE_EQ(found.value().footer.archive_size, uint64_t{101 + kFooterSizeBytes});
}

TEST(format_footer_search_rejects_bad_crc_candidate) {
    std::vector<std::byte> buffer;
    const std::array<std::byte, kFooterSizeBytes> valid = make_footer_bytes(make_footer(128));
    buffer.insert(buffer.end(), valid.begin(), valid.end());

    std::array<std::byte, kFooterSizeBytes> corrupt = make_footer_bytes(make_footer(128));
    corrupt[0x38] = static_cast<std::byte>(std::to_integer<uint8_t>(corrupt[0x38]) ^ 0xFFu);
    buffer.insert(buffer.end(), corrupt.begin(), corrupt.end());

    // The candidate at the end has a broken CRC and is skipped; the earlier
    // valid footer is returned.
    const Result<FooterLocation> found = find_footer(buffer);
    REQUIRE(found.ok());
    REQUIRE_EQ(found.value().offset, uint64_t{0});
}

TEST(format_footer_search_prefers_last_valid_candidate) {
    std::vector<std::byte> buffer;
    const std::array<std::byte, kFooterSizeBytes> first = make_footer_bytes(make_footer(128));
    const std::array<std::byte, kFooterSizeBytes> second = make_footer_bytes(make_footer(128));
    buffer.insert(buffer.end(), first.begin(), first.end());
    buffer.insert(buffer.end(), second.begin(), second.end());

    // Both are valid; the first one found from the end is authoritative.
    const Result<FooterLocation> found = find_footer(buffer);
    REQUIRE(found.ok());
    REQUIRE_EQ(found.value().offset, uint64_t{64});
}

TEST(format_footer_search_absent) {
    const std::vector<std::byte> buffer(256, std::byte{0});
    const Result<FooterLocation> found = find_footer(buffer);
    REQUIRE(!found.ok());
    REQUIRE(found.error() == FormatError::kFooterNotFound);
}

TEST(format_footer_search_buffer_too_small) {
    const std::vector<std::byte> buffer(10, std::byte{0});
    REQUIRE(find_footer(buffer).error() == FormatError::kFooterNotFound);
}
