#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

#include "digamma/format/block.hpp"
#include "digamma/format/errors.hpp"
#include "digamma/format/file_header.hpp"
#include "digamma/format/footer.hpp"
#include "digamma/format/metadata.hpp"
#include "digamma/format/toc.hpp"

namespace digamma::format {

// A block as described by both BLKX and the BLK header that starts it.
struct BlockInfo {
    BlockIndexEntry index;
    BlockHeader header;
    // False when BLKF_CHECKSUM is set but checksum_alg is not implemented
    // (algorithms 2..4 are reserved in v1): the reader skipped verification
    // and callers should surface a warning.
    bool checksum_supported = true;
};

// Eager, seekable reader skeleton: open() validates the header, locates the
// footer, decodes the tail chunks (TOC / BLKX / PATHX / META) and the block
// index. It never reads out of bounds and reports corruption through
// FormatError instead of throwing.
class ArchiveReader {
public:
    static Result<ArchiveReader> open(std::span<const std::byte> archive) noexcept;
    static Result<ArchiveReader> open_file(const std::filesystem::path& path) noexcept;

    [[nodiscard]] const FileHeader& header() const noexcept { return header_; }
    [[nodiscard]] const Footer& footer() const noexcept { return footer_; }
    [[nodiscard]] const Toc& toc() const noexcept { return toc_; }
    [[nodiscard]] const std::vector<BlockInfo>& blocks() const noexcept { return blocks_; }
    [[nodiscard]] uint64_t block_count() const noexcept { return blocks_.size(); }
    [[nodiscard]] const Pathx& pathx() const noexcept { return pathx_; }
    [[nodiscard]] bool has_pathx() const noexcept { return has_pathx_; }
    [[nodiscard]] const MetaInfo& meta() const noexcept { return meta_; }
    [[nodiscard]] bool has_meta() const noexcept { return has_meta_; }

private:
    ArchiveReader() = default;

    FileHeader header_;
    Footer footer_;
    Toc toc_;
    std::vector<BlockInfo> blocks_;
    Pathx pathx_;
    bool has_pathx_ = false;
    MetaInfo meta_;
    bool has_meta_ = false;
};

}  // namespace digamma::format
