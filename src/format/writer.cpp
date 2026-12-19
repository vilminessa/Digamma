#include "digamma/format/writer.hpp"

#include <array>
#include <utility>

#include "digamma/format/chunk.hpp"
#include "digamma/format/file_header.hpp"
#include "digamma/format/footer.hpp"

namespace digamma::format {

Result<std::vector<std::byte>> build_archive_no_blocks(const Toc& toc, uint32_t block_alignment) {
    if (!is_valid_block_alignment(block_alignment)) {
        return FormatError::kBadAlignment;
    }

    const Result<std::vector<std::byte>> toc_payload = encode_toc(toc);
    if (!toc_payload.ok()) {
        return toc_payload.error();
    }
    const std::vector<std::byte> toc_chunk = build_store_chunk(kChunkToc, 1, toc_payload.value());

    const uint64_t toc_offset = align_up(kFileHeaderSize, block_alignment);
    const uint64_t footer_offset = toc_offset + toc_chunk.size();
    const uint64_t archive_size = footer_offset + kFooterSize;

    FileHeader header;
    header.toc_offset = toc_offset;
    header.blkx_offset = kNoOffset;
    header.pathx_offset = kNoOffset;
    header.block_count = 0;
    header.entry_count = toc.entries.size();
    header.block_alignment = block_alignment;

    std::vector<std::byte> archive(static_cast<std::size_t>(archive_size), std::byte{0});

    std::array<std::byte, kFileHeaderSize> header_bytes{};
    const FormatError header_error = encode_file_header(header, header_bytes);
    if (header_error != FormatError::kOk) {
        return header_error;
    }
    for (std::size_t index = 0; index < header_bytes.size(); ++index) {
        archive[index] = header_bytes[index];
    }
    for (std::size_t index = 0; index < toc_chunk.size(); ++index) {
        archive[static_cast<std::size_t>(toc_offset) + index] = toc_chunk[index];
    }

    Footer footer;
    footer.archive_size = archive_size;
    footer.toc_offset = toc_offset;
    footer.blkx_offset = kNoOffset;
    footer.pathx_offset = kNoOffset;
    footer.toc_size = static_cast<uint32_t>(toc_payload.value().size());
    footer.blkx_size = 0;
    footer.pathx_size = 0;
    footer.flags = 0;

    std::array<std::byte, kFooterSize> footer_bytes{};
    const FormatError footer_error = encode_footer(footer, footer_bytes);
    if (footer_error != FormatError::kOk) {
        return footer_error;
    }
    for (std::size_t index = 0; index < footer_bytes.size(); ++index) {
        archive[static_cast<std::size_t>(footer_offset) + index] = footer_bytes[index];
    }

    return archive;
}

std::vector<std::byte> build_empty_archive() {
    const Result<std::vector<std::byte>> archive = build_archive_no_blocks(Toc{});
    return archive.ok() ? archive.value() : std::vector<std::byte>{};
}

}  // namespace digamma::format
