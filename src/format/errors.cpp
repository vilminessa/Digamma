#include "digamma/format/errors.hpp"

namespace digamma::format {

const char* to_string(FormatError error) noexcept {
    switch (error) {
        case FormatError::kOk:
            return "ok";
        case FormatError::kTruncated:
            return "truncated input";
        case FormatError::kBadMagic:
            return "bad magic";
        case FormatError::kBadVersion:
            return "unsupported version";
        case FormatError::kBadHeaderSize:
            return "bad header size";
        case FormatError::kBadHeaderCrc:
            return "bad header CRC32C";
        case FormatError::kBadFooterCrc:
            return "bad footer CRC32C";
        case FormatError::kBadChunkCrc:
            return "bad chunk CRC32C";
        case FormatError::kBadBlockCrc:
            return "bad block CRC32C";
        case FormatError::kBadReserved:
            return "reserved field is not zero";
        case FormatError::kUnknownRequiredFlag:
            return "unknown required flag";
        case FormatError::kUnknownCriticalChunk:
            return "unknown critical chunk";
        case FormatError::kUnknownChunkFlags:
            return "unknown chunk flags";
        case FormatError::kBadChunkType:
            return "unexpected chunk type";
        case FormatError::kBadChunkVersion:
            return "unexpected chunk version";
        case FormatError::kBadChunkOrder:
            return "chunks out of order";
        case FormatError::kCompressedMismatch:
            return "compressed size mismatch";
        case FormatError::kUnsupportedCodec:
            return "codec not supported yet";
        case FormatError::kCodecError:
            return "codec failure";
        case FormatError::kBadArchiveSize:
            return "archive size mismatch";
        case FormatError::kFooterNotFound:
            return "footer not found";
        case FormatError::kOffsetOutOfRange:
            return "offset out of range";
        case FormatError::kSentinelNotAllowed:
            return "sentinel without streamed flag";
        case FormatError::kBadAlignment:
            return "bad block alignment";
        case FormatError::kBadBlockSize:
            return "bad default block size";
        case FormatError::kBlockSizeOutOfRange:
            return "block size out of range";
        case FormatError::kTooManyBlocks:
            return "too many blocks";
        case FormatError::kBadBlockIndex:
            return "block index mismatch";
        case FormatError::kBlockCountMismatch:
            return "block count mismatch";
        case FormatError::kBadBlockFlags:
            return "bad block flags";
        case FormatError::kBadChecksumAlg:
            return "bad checksum algorithm";
        case FormatError::kBadVarint:
            return "bad varint";
        case FormatError::kBadToc:
            return "bad TOC";
        case FormatError::kBadEntry:
            return "bad TOC entry";
        case FormatError::kDuplicateEntry:
            return "duplicate TOC entry";
        case FormatError::kBadParent:
            return "bad PARENT reference";
        case FormatError::kBadProperty:
            return "bad property";
        case FormatError::kMissingProperty:
            return "missing required property";
        case FormatError::kDuplicateProperty:
            return "duplicate property";
        case FormatError::kBadName:
            return "bad name";
        case FormatError::kBadExtents:
            return "bad extents";
        case FormatError::kBadExtra:
            return "bad EXTRA field";
        case FormatError::kBadMeta:
            return "bad META";
        case FormatError::kBadPathx:
            return "bad PATHX";
        case FormatError::kTooLarge:
            return "value too large";
        case FormatError::kTrailingData:
            return "trailing data after footer";
        case FormatError::kNonZeroPadding:
            return "non-zero padding";
        case FormatError::kNotSeekable:
            return "input is not seekable";
        case FormatError::kBlockOverlap:
            return "overlapping blocks";
        case FormatError::kFlagMismatch:
            return "header/footer flags mismatch";
        case FormatError::kOffsetMismatch:
            return "header offset hint contradicts the footer";
        case FormatError::kBadChunkClass:
            return "bad chunk class byte";
        case FormatError::kIoError:
            return "I/O error";
        case FormatError::kOutOfMemory:
            return "out of memory";
    }
    return "unknown error";
}

}  // namespace digamma::format
