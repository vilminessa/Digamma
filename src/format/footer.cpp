#include "digamma/format/footer.hpp"

#include <algorithm>
#include <array>
#include <vector>

#include "digamma/format/byte_source.hpp"
#include "digamma/util/byte_io.hpp"
#include "digamma/util/crc32c.hpp"

namespace digamma::format {
namespace {

constexpr std::size_t kFooterCrcCoverage = 0x38;  // bytes 0x00..0x37

}  // namespace

FormatError encode_footer(const Footer& footer, std::span<std::byte, kFooterSize> out) noexcept {
    for (std::size_t index = 0; index < out.size(); ++index) {
        out[index] = std::byte{0};
    }
    for (std::size_t index = 0; index < kMagic2.size(); ++index) {
        out[index] = kMagic2[index];
    }
    util::store_u64_le(out.data() + 0x08, footer.archive_size);
    util::store_u64_le(out.data() + 0x10, footer.toc_offset);
    util::store_u64_le(out.data() + 0x18, footer.blkx_offset);
    util::store_u64_le(out.data() + 0x20, footer.pathx_offset);
    util::store_u32_le(out.data() + 0x28, footer.toc_size);
    util::store_u32_le(out.data() + 0x2C, footer.blkx_size);
    util::store_u32_le(out.data() + 0x30, footer.pathx_size);
    util::store_u32_le(out.data() + 0x34, footer.flags);

    const uint32_t crc = util::crc32c(out.first(kFooterCrcCoverage));
    util::store_u32_le(out.data() + 0x38, crc);
    // 0x3C reserved u32, already zero.
    return FormatError::kOk;
}

Result<Footer> decode_footer(std::span<const std::byte, kFooterSize> in) noexcept {
    if (!std::equal(kMagic2.begin(), kMagic2.end(), in.begin())) {
        return FormatError::kBadMagic;
    }

    Footer footer;
    footer.archive_size = util::load_u64_le(in.data() + 0x08);
    footer.toc_offset = util::load_u64_le(in.data() + 0x10);
    footer.blkx_offset = util::load_u64_le(in.data() + 0x18);
    footer.pathx_offset = util::load_u64_le(in.data() + 0x20);
    footer.toc_size = util::load_u32_le(in.data() + 0x28);
    footer.blkx_size = util::load_u32_le(in.data() + 0x2C);
    footer.pathx_size = util::load_u32_le(in.data() + 0x30);
    footer.flags = util::load_u32_le(in.data() + 0x34);

    const uint32_t stored_crc = util::load_u32_le(in.data() + 0x38);
    if (util::crc32c(in.first(kFooterCrcCoverage)) != stored_crc) {
        return FormatError::kBadFooterCrc;
    }
    if (util::load_u32_le(in.data() + 0x3C) != 0) {
        return FormatError::kBadReserved;
    }

    return footer;
}

bool footer_bounds_valid(const Footer& footer) noexcept {
    if (footer.archive_size > kMaxArchiveSize) {
        return false;
    }
    const auto within = [&](uint64_t offset, uint64_t size) {
        return offset <= footer.archive_size && size <= footer.archive_size - offset;
    };
    if (!within(footer.toc_offset, footer.toc_size)) {
        return false;
    }
    if (footer.blkx_offset != kNoOffset && !within(footer.blkx_offset, footer.blkx_size)) {
        return false;
    }
    if (footer.pathx_offset != kNoOffset && !within(footer.pathx_offset, footer.pathx_size)) {
        return false;
    }
    return true;
}

Result<FooterLocation> find_footer(ByteSource& source) noexcept {
    const uint64_t file_size = source.size();
    if (file_size < kFooterSize) {
        return FormatError::kFooterNotFound;
    }

    // Fast path: in v1 the footer is the last 64 bytes.
    {
        std::array<std::byte, kFooterSize> bytes{};
        if (const FormatError error = source.read(file_size - kFooterSize, bytes); error != FormatError::kOk) {
            return error;
        }
        const Result<Footer> decoded = decode_footer(bytes);
        if (decoded.ok() && decoded.value().archive_size == file_size && footer_bounds_valid(decoded.value())) {
            return FooterLocation{file_size - kFooterSize, decoded.value()};
        }
    }

    // Slow path: 64 KiB windows with kFooterSize-1 bytes of overlap.
    constexpr uint64_t kWindow = 64 * 1024;
    constexpr uint64_t kOverlap = kFooterSize - 1;
    uint64_t end = file_size;
    while (end > 0) {
        const uint64_t start = end > kWindow ? end - kWindow : 0;
        const uint64_t length = end - start;
        std::vector<std::byte> window(static_cast<std::size_t>(length));
        if (const FormatError error = source.read(start, window); error != FormatError::kOk) {
            return error;
        }
        if (length >= kFooterSize) {
            for (uint64_t position = length - kFooterSize + 1; position-- > 0;) {
                if (!std::equal(kMagic2.begin(), kMagic2.end(),
                                window.begin() + static_cast<std::ptrdiff_t>(position))) {
                    continue;
                }
                const std::span<const std::byte, kFooterSize> candidate(window.data() + position, kFooterSize);
                const Result<Footer> decoded = decode_footer(candidate);
                if (decoded.ok() && decoded.value().archive_size == file_size &&
                    footer_bounds_valid(decoded.value())) {
                    return FooterLocation{start + position, decoded.value()};
                }
            }
        }
        if (start == 0) {
            break;
        }
        end = start + kOverlap;
    }

    return FormatError::kFooterNotFound;
}

Result<FooterLocation> find_footer(std::span<const std::byte> archive) noexcept {
    SpanByteSource source(archive);
    return find_footer(source);
}

}  // namespace digamma::format
