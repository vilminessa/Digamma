#include "digamma/format/footer.hpp"

#include <algorithm>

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

Result<FooterLocation> find_footer(std::span<const std::byte> archive) noexcept {
    if (archive.size() < kFooterSize) {
        return FormatError::kFooterNotFound;
    }

    // Walk candidate positions from the end towards the start.
    for (std::size_t position = archive.size() - kFooterSize + 1; position-- > 0;) {
        if (!std::equal(kMagic2.begin(), kMagic2.end(), archive.begin() + static_cast<std::ptrdiff_t>(position))) {
            continue;
        }
        const std::span<const std::byte, kFooterSize> candidate(archive.data() + position, kFooterSize);
        const Result<Footer> decoded = decode_footer(candidate);
        if (!decoded.ok()) {
            continue;  // bad CRC / bad magic / bad reserved: reject and keep scanning
        }
        const Footer& footer = decoded.value();
        if (footer.archive_size != archive.size()) {
            continue;
        }
        if (!footer_bounds_valid(footer)) {
            continue;
        }
        return FooterLocation{static_cast<uint64_t>(position), footer};
    }

    return FormatError::kFooterNotFound;
}

}  // namespace digamma::format
