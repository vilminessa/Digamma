#pragma once

#include <cstdint>
#include <span>

#include "digamma/format/constants.hpp"
#include "digamma/format/errors.hpp"

namespace digamma::format {

// Fixed 128-byte header at offset 0 of every archive.
struct FileHeader {
    uint16_t format_version = kFormatVersion;
    uint16_t min_reader_version = kWriterMinReaderVersion;
    uint32_t header_size = kFileHeaderSize;
    uint64_t flags_required = 0;
    uint64_t flags_optional = 0;
    uint64_t toc_offset = 0;
    uint64_t blkx_offset = kNoOffset;
    uint64_t pathx_offset = kNoOffset;
    uint64_t total_size_original = 0;
    uint64_t total_size_payload = 0;
    uint64_t block_count = 0;
    uint64_t entry_count = 0;
    uint32_t block_alignment = kDefaultBlockAlignment;
    uint32_t default_block_size = kDefaultBlockSize;
    uint32_t creator_version = 0x0001'0000;  // 1.0.0

    [[nodiscard]] bool streamed() const noexcept { return (flags_optional & kHdrfStreamed) != 0; }
    [[nodiscard]] bool has_meta() const noexcept { return (flags_optional & kHdrfMeta) != 0; }
};

// Serializes header into exactly 128 bytes, computing header_crc32c.
// Returns kBadAlignment / kBadBlockSize when a limits field is invalid.
[[nodiscard]] FormatError encode_file_header(const FileHeader& header,
                                            std::span<std::byte, kFileHeaderSize> out) noexcept;

// Parses and validates a 128-byte header: magic, size, CRC, version, required
// flags, reserved bytes, alignment/size limits and the streamed sentinel rule.
[[nodiscard]] Result<FileHeader> decode_file_header(std::span<const std::byte, kFileHeaderSize> in) noexcept;

}  // namespace digamma::format
