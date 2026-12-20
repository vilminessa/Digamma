#pragma once

#include <cstdint>
#include <span>

#include "digamma/format/constants.hpp"
#include "digamma/format/errors.hpp"

namespace digamma::format {

class ByteSource;

// Fixed 64-byte trailer: the authoritative source of offsets and sizes.
struct Footer {
    uint64_t archive_size = 0;
    uint64_t toc_offset = 0;
    uint64_t blkx_offset = kNoOffset;
    uint64_t pathx_offset = kNoOffset;
    uint32_t toc_size = 0;
    uint32_t blkx_size = 0;
    uint32_t pathx_size = 0;
    uint32_t flags = 0;  // low 32 bits of FileHeader::flags_required
};

struct FooterLocation {
    uint64_t offset = 0;
    Footer footer;
};

[[nodiscard]] FormatError encode_footer(const Footer& footer, std::span<std::byte, kFooterSize> out) noexcept;

// Parses one 64-byte footer: magic, CRC and the reserved word.
[[nodiscard]] Result<Footer> decode_footer(std::span<const std::byte, kFooterSize> in) noexcept;

// Scans backwards for a candidate footer. A candidate is only accepted when
// its CRC is valid, archive_size equals the real source size and every offset
// and size fits inside the archive. The first valid candidate from the end wins.
[[nodiscard]] Result<FooterLocation> find_footer(ByteSource& source) noexcept;

// Convenience overload over an in-memory archive.
[[nodiscard]] Result<FooterLocation> find_footer(std::span<const std::byte> archive) noexcept;

// Checks that footer offsets/sizes lie inside archive_size (used by both
// find_footer and the reader).
[[nodiscard]] bool footer_bounds_valid(const Footer& footer) noexcept;

}  // namespace digamma::format
