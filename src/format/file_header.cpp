#include "digamma/format/file_header.hpp"

#include <algorithm>
#include <array>

#include "digamma/util/byte_io.hpp"
#include "digamma/util/crc32c.hpp"

namespace digamma::format {
namespace {

constexpr std::size_t kHeaderCrcCoverage = 0x64;  // bytes 0x00..0x63

void put_u16(std::span<std::byte> out, std::size_t offset, uint16_t value) noexcept {
    util::store_u16_le(out.data() + offset, value);
}

void put_u32(std::span<std::byte> out, std::size_t offset, uint32_t value) noexcept {
    util::store_u32_le(out.data() + offset, value);
}

void put_u64(std::span<std::byte> out, std::size_t offset, uint64_t value) noexcept {
    util::store_u64_le(out.data() + offset, value);
}

}  // namespace

FormatError encode_file_header(const FileHeader& header, std::span<std::byte, kFileHeaderSize> out) noexcept {
    if (!is_valid_block_alignment(header.block_alignment)) {
        return FormatError::kBadAlignment;
    }
    if (header.default_block_size < kMinDefaultBlockSize || header.default_block_size > kMaxDefaultBlockSize ||
        header.default_block_size % 4096 != 0) {
        return FormatError::kBadBlockSize;
    }

    for (std::size_t index = 0; index < out.size(); ++index) {
        out[index] = std::byte{0};
    }
    for (std::size_t index = 0; index < kMagic1.size(); ++index) {
        out[index] = kMagic1[index];
    }
    put_u16(out, 0x08, header.format_version);
    put_u16(out, 0x0A, header.min_reader_version);
    put_u32(out, 0x0C, header.header_size);
    put_u64(out, 0x10, header.flags_required);
    put_u64(out, 0x18, header.flags_optional);
    put_u64(out, 0x20, header.toc_offset);
    put_u64(out, 0x28, header.blkx_offset);
    put_u64(out, 0x30, header.pathx_offset);
    put_u64(out, 0x38, header.total_size_original);
    put_u64(out, 0x40, header.total_size_payload);
    put_u64(out, 0x48, header.block_count);
    put_u64(out, 0x50, header.entry_count);
    put_u32(out, 0x58, header.block_alignment);
    put_u32(out, 0x5C, header.default_block_size);
    put_u32(out, 0x60, header.creator_version);

    const uint32_t crc = util::crc32c(out.first(kHeaderCrcCoverage));
    put_u32(out, 0x64, crc);
    // 0x68..0x7F reserved, already zero.
    return FormatError::kOk;
}

Result<FileHeader> decode_file_header(std::span<const std::byte, kFileHeaderSize> in) noexcept {
    if (!std::equal(kMagic1.begin(), kMagic1.end(), in.begin())) {
        return FormatError::kBadMagic;
    }

    FileHeader header;
    header.format_version = util::load_u16_le(in.data() + 0x08);
    header.min_reader_version = util::load_u16_le(in.data() + 0x0A);
    header.header_size = util::load_u32_le(in.data() + 0x0C);
    header.flags_required = util::load_u64_le(in.data() + 0x10);
    header.flags_optional = util::load_u64_le(in.data() + 0x18);
    header.toc_offset = util::load_u64_le(in.data() + 0x20);
    header.blkx_offset = util::load_u64_le(in.data() + 0x28);
    header.pathx_offset = util::load_u64_le(in.data() + 0x30);
    header.total_size_original = util::load_u64_le(in.data() + 0x38);
    header.total_size_payload = util::load_u64_le(in.data() + 0x40);
    header.block_count = util::load_u64_le(in.data() + 0x48);
    header.entry_count = util::load_u64_le(in.data() + 0x50);
    header.block_alignment = util::load_u32_le(in.data() + 0x58);
    header.default_block_size = util::load_u32_le(in.data() + 0x5C);
    header.creator_version = util::load_u32_le(in.data() + 0x60);

    if (header.header_size != kFileHeaderSize) {
        return FormatError::kBadHeaderSize;
    }

    const uint32_t stored_crc = util::load_u32_le(in.data() + 0x64);
    if (util::crc32c(in.first(kHeaderCrcCoverage)) != stored_crc) {
        return FormatError::kBadHeaderCrc;
    }

    for (std::size_t offset = 0x68; offset < kFileHeaderSize; ++offset) {
        if (in[offset] != std::byte{0}) {
            return FormatError::kBadReserved;
        }
    }

    if (header.format_version != kFormatVersion || header.min_reader_version > kReaderCapability) {
        return FormatError::kBadVersion;
    }
    // The v1 reader implements none of the required features, so any non-zero
    // flags_required -- known bit or not -- is rejected.
    if (header.flags_required != 0) {
        return FormatError::kUnknownRequiredFlag;
    }
    if (!is_valid_block_alignment(header.block_alignment)) {
        return FormatError::kBadAlignment;
    }
    if (header.default_block_size < kMinDefaultBlockSize || header.default_block_size > kMaxDefaultBlockSize ||
        header.default_block_size % 4096 != 0) {
        return FormatError::kBadBlockSize;
    }

    if (!header.streamed()) {
        if (header.toc_offset == kNoOffset || header.total_size_original == kNoOffset ||
            header.total_size_payload == kNoOffset || header.block_count == kNoOffset ||
            header.entry_count == kNoOffset) {
            return FormatError::kSentinelNotAllowed;
        }
    }

    return header;
}

}  // namespace digamma::format
