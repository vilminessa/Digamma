#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace digamma::format {

// UINT64_MAX in an offset/size field means "absent" (or "unknown" while
// streaming). It is spelled out once so call sites stay readable.
inline constexpr uint64_t kNoOffset = UINT64_MAX;

// ---------------------------------------------------------------------------
// Magic numbers
// ---------------------------------------------------------------------------

// Start of an archive: D7 44 47 4D 0D 0A 1A 06.
inline constexpr std::array<std::byte, 8> kMagic1{
    std::byte{0xD7}, std::byte{0x44}, std::byte{0x47}, std::byte{0x4D},
    std::byte{0x0D}, std::byte{0x0A}, std::byte{0x1A}, std::byte{0x06}};

// Footer: D7 44 47 4D 45 4E 44 06.
inline constexpr std::array<std::byte, 8> kMagic2{
    std::byte{0xD7}, std::byte{0x44}, std::byte{0x47}, std::byte{0x4D},
    std::byte{0x45}, std::byte{0x4E}, std::byte{0x44}, std::byte{0x06}};

// Block header: 42 4C 4B 06 ("BLK" + 0x06).
inline constexpr std::array<std::byte, 4> kBlockMagic{
    std::byte{0x42}, std::byte{0x4C}, std::byte{0x4B}, std::byte{0x06}};

inline constexpr uint16_t kFormatVersion = 6;

// Highest min_reader_version this reader implements. The decoder accepts an
// archive when min_reader_version <= kReaderCapability.
inline constexpr uint16_t kReaderCapability = 6;

// Value this writer puts into min_reader_version by default: the minimum a
// reader must support for the features actually used. Every v1 feature needs
// revision 6, so this equals kFormatVersion today.
inline constexpr uint16_t kWriterMinReaderVersion = 6;

// ---------------------------------------------------------------------------
// Fixed structure sizes
// ---------------------------------------------------------------------------

inline constexpr uint32_t kFileHeaderSize = 128;
inline constexpr uint32_t kFooterSize = 64;
inline constexpr uint32_t kChunkHeaderSize = 32;
inline constexpr uint32_t kBlockHeaderSize = 32;
inline constexpr uint32_t kBlockIndexEntrySize = 32;

inline constexpr uint32_t kDefaultBlockAlignment = 4096;
inline constexpr uint32_t kDefaultBlockSize = 4u * 1024u * 1024u;

// ---------------------------------------------------------------------------
// Chunk type registry: three ASCII mnemonic bytes + class byte
// (0x00 ancillary, 0x80 critical), stored as a little-endian u32 FourCC.
// ---------------------------------------------------------------------------

[[nodiscard]] constexpr uint32_t make_fourcc(char a, char b, char c, uint8_t cls) noexcept {
    return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) |
           (static_cast<uint32_t>(cls) << 24);
}

inline constexpr uint32_t kChunkMeta = make_fourcc('M', 'E', 'T', 0x00);
inline constexpr uint32_t kChunkToc = make_fourcc('T', 'O', 'C', 0x80);
inline constexpr uint32_t kChunkBlkx = make_fourcc('B', 'L', 'K', 0x80);
inline constexpr uint32_t kChunkPathx = make_fourcc('P', 'A', 'T', 0x00);
inline constexpr uint32_t kChunkCodx = make_fourcc('C', 'O', 'D', 0x00);
inline constexpr uint32_t kChunkEncr = make_fourcc('E', 'N', 'C', 0x80);

// Only two class bytes are defined. Anything else is a hard error.
inline constexpr uint8_t kChunkClassAncillary = 0x00;
inline constexpr uint8_t kChunkClassCritical = 0x80;

[[nodiscard]] constexpr uint8_t chunk_class(uint32_t type) noexcept {
    return static_cast<uint8_t>((type >> 24) & 0xFFu);
}

[[nodiscard]] constexpr bool is_valid_chunk_class(uint32_t type) noexcept {
    const uint8_t cls = chunk_class(type);
    return cls == kChunkClassAncillary || cls == kChunkClassCritical;
}

// A chunk type is critical when its class byte is exactly 0x80.
[[nodiscard]] constexpr bool is_critical_chunk(uint32_t type) noexcept {
    return chunk_class(type) == kChunkClassCritical;
}

// ---------------------------------------------------------------------------
// FileHeader flags
// ---------------------------------------------------------------------------

// flags_required: an unknown bit is a hard error.
inline constexpr uint64_t kHdrfEncrypted = 1ull << 0;
inline constexpr uint64_t kHdrfMultivolume = 1ull << 1;
inline constexpr uint64_t kHdrfPatch = 1ull << 2;
inline constexpr uint64_t kHdrfFilters = 1ull << 3;
inline constexpr uint64_t kHdrfDedup = 1ull << 4;
inline constexpr uint64_t kHdrfRequiredKnownMask = (1ull << 5) - 1;

// flags_optional: an unknown bit is ignored.
inline constexpr uint64_t kHdrfStreamed = 1ull << 0;
inline constexpr uint64_t kHdrfSolid = 1ull << 1;
inline constexpr uint64_t kHdrfMeta = 1ull << 2;
inline constexpr uint64_t kHdrfPathx = 1ull << 3;
inline constexpr uint64_t kHdrfBlkx = 1ull << 4;
inline constexpr uint64_t kHdrfFileHashes = 1ull << 5;
inline constexpr uint64_t kHdrfNamesUtf8 = 1ull << 6;

// ---------------------------------------------------------------------------
// Chunk flags
// ---------------------------------------------------------------------------

inline constexpr uint16_t kChfCompressed = 1u << 0;
inline constexpr uint16_t kChfKnownMask = kChfCompressed;

// ---------------------------------------------------------------------------
// Block / BLKX flags
// ---------------------------------------------------------------------------

inline constexpr uint16_t kBlkfCompressed = 1u << 0;
inline constexpr uint16_t kBlkfChecksum = 1u << 1;
inline constexpr uint16_t kBlkfKnownMask = kBlkfCompressed | kBlkfChecksum;

// ---------------------------------------------------------------------------
// TOC flags
// ---------------------------------------------------------------------------

inline constexpr uint64_t kTocfCodecTable = 1ull << 0;
inline constexpr uint64_t kTocfTimes = 1ull << 1;
inline constexpr uint64_t kTocfHashes = 1ull << 2;
inline constexpr uint64_t kTocfLinks = 1ull << 3;
inline constexpr uint64_t kTocfExtra = 1ull << 4;
inline constexpr uint64_t kTocfNamesUtf8 = 1ull << 5;
// Bits 6..31 are required (unknown -> error); bits 32..63 are optional.
inline constexpr uint64_t kTocfRequiredUnknownMask = 0xFFFF'FFC0ull;

// ---------------------------------------------------------------------------
// Codec ids
// ---------------------------------------------------------------------------

inline constexpr uint16_t kCodecStore = 0x00;
inline constexpr uint16_t kCodecDglz = 0x10;
inline constexpr uint16_t kCodecDglz2 = 0x11;
// The container field is u16, but only 0x00..0xFF are assigned. Ids above 0xFF
// are reserved until the codec API widens.
inline constexpr uint16_t kCodecMaxAssigned = 0xFF;

// ---------------------------------------------------------------------------
// TOC property ids
// ---------------------------------------------------------------------------

inline constexpr uint64_t kPropType = 0x01;
inline constexpr uint64_t kPropName = 0x02;
inline constexpr uint64_t kPropParent = 0x03;
inline constexpr uint64_t kPropMtime = 0x04;
inline constexpr uint64_t kPropCtime = 0x05;
inline constexpr uint64_t kPropAtime = 0x06;
inline constexpr uint64_t kPropMode = 0x07;
inline constexpr uint64_t kPropDosAttr = 0x08;
inline constexpr uint64_t kPropSize = 0x09;
inline constexpr uint64_t kPropExtents = 0x0A;
inline constexpr uint64_t kPropFileHash = 0x0B;
inline constexpr uint64_t kPropSymlinkTarget = 0x0C;
inline constexpr uint64_t kPropLinkGroup = 0x0D;
inline constexpr uint64_t kPropExtra = 0x0E;
inline constexpr uint64_t kPropUnsafePath = 0x0F;

// Unknown pids >= this value are a hard error; smaller ones are skipped.
inline constexpr uint64_t kPidRequiredThreshold = 0x8000;

// EXTRA nested pids.
inline constexpr uint64_t kExtraSourcePath = 0x01;
inline constexpr uint64_t kExtraWinReparseTag = 0x02;
inline constexpr uint64_t kExtraUnixUid = 0x03;
inline constexpr uint64_t kExtraUnixGid = 0x04;
inline constexpr uint64_t kExtraCreator = 0x05;
inline constexpr uint64_t kExtraComment = 0x06;

// META keys.
inline constexpr uint64_t kMetaCreatorName = 0x01;
inline constexpr uint64_t kMetaCreatorVersion = 0x02;
inline constexpr uint64_t kMetaCreatedNs = 0x03;
inline constexpr uint64_t kMetaOs = 0x04;
inline constexpr uint64_t kMetaComment = 0x05;
inline constexpr uint64_t kMetaSourceRoot = 0x06;
inline constexpr uint64_t kMetaCompressionMode = 0x07;

// ---------------------------------------------------------------------------
// Limits
// ---------------------------------------------------------------------------

inline constexpr uint32_t kMaxBlockUncompressed = 1u << 30;       // 1 GiB
inline constexpr uint32_t kMinDefaultBlockSize = 256u * 1024u;    // 256 KiB
inline constexpr uint32_t kMaxDefaultBlockSize = 256u * 1024u * 1024u; // 256 MiB
inline constexpr uint64_t kMaxBlockCount = 134217727ull;
inline constexpr uint32_t kMaxNameSegment = 1u << 20;             // 1 MiB
inline constexpr uint64_t kMaxArchiveSize = (1ull << 63) - 1;

[[nodiscard]] constexpr bool is_valid_block_alignment(uint32_t alignment) noexcept {
    return alignment == 512 || alignment == 4096 || alignment == 65536;
}

// align(x, a) for a power of two a.
[[nodiscard]] constexpr uint64_t align_up(uint64_t x, uint64_t a) noexcept {
    return (x + a - 1) & ~(a - 1);
}

// Zero padding needed to round size up to a multiple of 8.
[[nodiscard]] constexpr uint64_t pad_to_8(uint64_t size) noexcept {
    return (8 - (size % 8)) % 8;
}

}  // namespace digamma::format
