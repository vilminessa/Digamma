#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <vector>

#include "digamma/format/block.hpp"
#include "digamma/format/byte_source.hpp"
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
    // (algorithms 2..4 are reserved in v1): callers should warn.
    bool checksum_supported = true;
};

// Decodes one codec bitstream read from a chunk. The format layer never links a
// codec: core implements this with its codec registry, tests use
// StoreOnlyDecoder.
class ChunkDecoder {
public:
    virtual ~ChunkDecoder() = default;

    // `codec_table` is the TOC codec table (empty while decoding the TOC
    // itself, because a compressed TOC cannot describe its own parameters).
    [[nodiscard]] virtual Result<std::vector<std::byte>> decode(
        uint16_t codec_id, std::span<const std::byte> bitstream, uint64_t uncompressed_size,
        std::span<const CodecInfo> codec_table) const = 0;
};

// Accepts only uncompressed chunks; any compressed chunk is unsupported.
class StoreOnlyDecoder final : public ChunkDecoder {
public:
    [[nodiscard]] Result<std::vector<std::byte>> decode(uint16_t codec_id,
                                                        std::span<const std::byte> bitstream,
                                                        uint64_t uncompressed_size,
                                                        std::span<const CodecInfo> codec_table) const override;
};

// Seekable container reader shared by core and the format tests. It validates
// the header, locates the footer, decodes the tail chunks (TOC / BLKX / PATHX /
// META) and the block index, and exposes block payloads for on-demand decoding.
// It never reads out of bounds and reports corruption through FormatError
// instead of throwing.
class ArchiveReader {
public:
    ArchiveReader() = default;

    static Result<ArchiveReader> open(std::span<const std::byte> archive) noexcept;
    static Result<ArchiveReader> open(std::span<const std::byte> archive, const ChunkDecoder& decoder) noexcept;
    static Result<ArchiveReader> open_file(const std::filesystem::path& path) noexcept;
    static Result<ArchiveReader> open_file(const std::filesystem::path& path, const ChunkDecoder& decoder) noexcept;
    static Result<ArchiveReader> open(std::unique_ptr<ByteSource> source, const ChunkDecoder& decoder) noexcept;

    [[nodiscard]] const FileHeader& header() const noexcept { return header_; }
    [[nodiscard]] const Footer& footer() const noexcept { return footer_; }
    [[nodiscard]] const Toc& toc() const noexcept { return toc_; }
    [[nodiscard]] const std::vector<BlockInfo>& blocks() const noexcept { return blocks_; }
    [[nodiscard]] uint64_t block_count() const noexcept { return blocks_.size(); }
    [[nodiscard]] const Pathx& pathx() const noexcept { return pathx_; }
    [[nodiscard]] bool has_pathx() const noexcept { return has_pathx_; }
    [[nodiscard]] const MetaInfo& meta() const noexcept { return meta_; }
    [[nodiscard]] bool has_meta() const noexcept { return has_meta_; }
    [[nodiscard]] uint64_t archive_size() const noexcept { return source_ ? source_->size() : 0; }

    // Raw (possibly compressed) payload of one block, read on demand. Codec
    // dispatch and payload checksums belong to the caller.
    [[nodiscard]] Result<std::vector<std::byte>> read_block_payload(uint64_t index) const noexcept;

private:
    // The allocating part of open(): noexcept callers catch its failures.
    static Result<ArchiveReader> open_impl(std::unique_ptr<ByteSource> source,
                                           const ChunkDecoder& decoder);

    std::unique_ptr<ByteSource> source_;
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
