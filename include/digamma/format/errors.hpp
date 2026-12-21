#pragma once

#include <cstdint>
#include <optional>
#include <utility>

namespace digamma::format {

// Every failure the format layer can report. Functions never throw: a decoder
// either returns a value or one of these codes.
enum class FormatError : uint8_t {
    kOk = 0,
    kTruncated,           // input ends in the middle of a field
    kBadMagic,            // wrong magic bytes
    kBadVersion,          // unsupported format / minimum reader version
    kBadHeaderSize,       // header_size != 128
    kBadHeaderCrc,        // FileHeader CRC32C mismatch
    kBadFooterCrc,        // Footer CRC32C mismatch
    kBadChunkCrc,         // chunk payload CRC32C mismatch
    kBadBlockCrc,         // BLK header CRC32C mismatch
    kBadReserved,         // a reserved field is not zero
    kUnknownRequiredFlag, // a required flag bit is not understood
    kUnknownCriticalChunk,// critical chunk type (or BLK magic) not known
    kUnknownChunkFlags,   // chunk flags carry an unknown bit
    kBadChunkType,        // chunk type not allowed here
    kBadChunkVersion,     // critical chunk version != 1
    kBadChunkOrder,       // chunks out of order or a stray chunk
    kCompressedMismatch,  // stored_size / payload_size / codec frame disagree
    kUnsupportedCodec,    // codec id is reserved or not implemented yet
    kCodecError,          // the codec failed to decode a payload
    kBadArchiveSize,      // footer archive_size != actual size
    kFooterNotFound,      // no valid footer in the file
    kOffsetOutOfRange,    // an offset or size points past the archive
    kSentinelNotAllowed,  // UINT64_MAX used without HDRF_STREAMED
    kBadAlignment,        // block_alignment not in {512, 4096, 65536}
    kBadBlockSize,        // default_block_size out of range / not aligned
    kBlockSizeOutOfRange, // block uncompressed_size outside 1..1 GiB
    kTooManyBlocks,       // block_count above the limit
    kBadBlockIndex,       // BLK block_index / BLKX order mismatch
    kBlockCountMismatch,  // BLKX payload size != block_count * 32
    kBadBlockFlags,       // unknown BLK / BLKX flag bit
    kBadChecksumAlg,      // checksum algorithm reserved
    kBadVarint,           // malformed / non-canonical LEB128
    kBadToc,              // malformed TOC preamble
    kBadEntry,            // malformed TOC entry
    kDuplicateEntry,      // duplicate (PARENT, NAME) or duplicate property
    kBadParent,           // PARENT forward reference / not a directory
    kBadProperty,         // property value invalid
    kMissingProperty,     // a required property is absent
    kDuplicateProperty,   // the same pid appears twice in one entry
    kBadName,             // NAME / path segment invalid
    kBadExtents,          // EXTENTS invalid (length 0, overlap, block range)
    kBadExtra,            // EXTRA nested TLV invalid
    kBadMeta,             // META payload invalid
    kBadPathx,            // PATHX payload invalid
    kTooLarge,            // a count / length exceeds its limit
    kTrailingData,        // bytes after the footer (forbidden in v1)
    kNonZeroPadding,      // padding between structures is not zero
    kNotSeekable,         // streaming read is not supported in v1
    kBlockOverlap,        // two blocks overlap
    kFlagMismatch,        // footer.flags != low 32 bits of header.flags_required
    kOffsetMismatch,      // header offset hint contradicts the footer
    kBadChunkClass,       // chunk class byte is neither 0x00 nor 0x80
    kIoError,             // file could not be opened or read
    kOutOfMemory,         // an allocation failed while reading the archive
};

[[nodiscard]] const char* to_string(FormatError error) noexcept;

// Result<T> is a tiny expected-like wrapper (C++20 has no std::expected).
template <typename T>
class Result {
public:
    Result(T value) : value_(std::move(value)) {}
    Result(FormatError error) : error_(error) {}

    [[nodiscard]] bool ok() const noexcept { return value_.has_value(); }
    [[nodiscard]] explicit operator bool() const noexcept { return ok(); }

    [[nodiscard]] FormatError error() const noexcept { return error_; }

    [[nodiscard]] const T& value() const& { return *value_; }
    [[nodiscard]] T& value() & { return *value_; }
    [[nodiscard]] T&& value() && { return std::move(*value_); }

    [[nodiscard]] const T& operator*() const& { return *value_; }
    [[nodiscard]] T& operator*() & { return *value_; }

private:
    std::optional<T> value_;
    FormatError error_ = FormatError::kOk;
};

}  // namespace digamma::format
