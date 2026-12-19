#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "digamma/format/constants.hpp"
#include "digamma/format/errors.hpp"

namespace digamma::format {

enum class EntryType : uint8_t {
    kFile = 0,
    kDir = 1,
    kSymlink = 2,
    kHardlink = 3,
    kOther = 4,
};

struct CodecInfo {
    uint16_t codec_id = 0;
    std::vector<std::byte> name;    // UTF-8, no NUL
    std::vector<std::byte> params;
};

// One run inside the solid stream. `block` is the absolute block index; the
// wire encoding stores deltas between consecutive runs.
struct Extent {
    uint64_t block = 0;
    uint64_t offset_in_block = 0;
    uint64_t length = 0;
};

struct FileHash {
    uint8_t algorithm = 1;  // 1 = BLAKE3-256
    std::array<std::byte, 32> digest{};
};

struct SymlinkTarget {
    uint8_t flags = 0;  // bit0 absolute, bit1 raw
    std::vector<std::byte> target;
};

// Raw EXTRA nested TLV item, preserved verbatim so unknown pids survive.
struct ExtraField {
    uint64_t pid = 0;
    std::vector<std::byte> value;
};

struct TocEntry {
    EntryType type = EntryType::kFile;
    std::vector<std::byte> name;
    uint8_t name_encoding = 0;  // 0 UTF-8, 1 raw
    std::optional<uint64_t> parent;
    std::optional<int64_t> mtime;
    std::optional<int64_t> ctime;
    std::optional<int64_t> atime;
    std::optional<uint32_t> mode;
    std::optional<uint32_t> dos_attr;
    std::optional<uint64_t> size;
    std::optional<std::vector<Extent>> extents;
    std::optional<FileHash> file_hash;
    std::optional<SymlinkTarget> symlink_target;
    std::optional<uint64_t> link_group;
    std::optional<std::vector<ExtraField>> extra;
    bool unsafe_path = false;
};

struct Toc {
    std::vector<CodecInfo> codecs;
    int64_t time_base = 0;
    uint64_t toc_flags = 0;
    std::vector<TocEntry> entries;
};

// Encodes the TOC payload (not the chunk header). Returns a validation error if
// the model is inconsistent (e.g. a file without SIZE/EXTENTS).
[[nodiscard]] Result<std::vector<std::byte>> encode_toc(const Toc& toc);

// Decodes and validates a TOC payload. Cross-entry rules (PARENT order,
// duplicates, pre-order) are enforced during decoding.
[[nodiscard]] Result<Toc> decode_toc(std::span<const std::byte> payload) noexcept;

// Validates EXTENTS against the block index (block range and in-block bounds).
// Called by the reader once BLKX is known.
[[nodiscard]] FormatError validate_toc_against_blocks(const Toc& toc,
                                                      std::span<const uint64_t> block_uncompressed_sizes) noexcept;

}  // namespace digamma::format
