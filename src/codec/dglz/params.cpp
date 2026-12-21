#include "digamma/codec/dglz/params.hpp"

#include <cstddef>
#include <new>
#include <stdexcept>

#include "digamma/codec/detail/byte_io.hpp"

namespace digamma::codec::dglz {
namespace {

// Writes the 24-byte block into `out`; no allocation, no bounds checks beyond
// the caller's guarantee that `out` points at kCodecParamsSize bytes.
void write_params(const CodecParams& params, std::byte* out) noexcept {
    for (std::size_t index = 0; index < kCodecParamsSize; ++index) {
        out[index] = std::byte{0};
    }
    out[0] = static_cast<std::byte>(params.version);
    out[1] = static_cast<std::byte>(params.lanes);
    out[2] = static_cast<std::byte>(params.rans_scale_bits);
    out[3] = static_cast<std::byte>(params.flags);
    out[4] = static_cast<std::byte>(params.segment_shift);
    out[5] = static_cast<std::byte>(params.min_match);
    // out[6..7] reserved0
    digamma::codec::store_u32_le(out + 8, params.substream_size);
    digamma::codec::store_u32_le(out + 12, params.max_match);
    digamma::codec::store_u32_le(out + 16, params.window);
    // out[20..23] reserved1
}

}  // namespace

bool CodecParams::valid() const noexcept {
    if (version != kCodecParamsVersion) {
        return false;
    }
    if (lanes == 0 || lanes > rans::kMaxLanes) {
        return false;
    }
    if (rans_scale_bits != kDefaultRansScaleBits) {
        return false;
    }
    if (flags != kFlagLz) {
        return false;
    }
    if (segment_shift != 0 && segment_shift != kDefaultSegmentShift) {
        return false;
    }
    if (min_match != kMinMatch) {
        return false;
    }
    if (substream_size != kDefaultSubstreamSize) {
        return false;
    }
    if (max_match < lz::kMinMatchEnc || max_match > lz::kMaxMatchEnc) {
        return false;
    }
    if (window > lz::kMaxWindow) {
        return false;
    }
    if (reserved != 0) {
        return false;
    }
    return true;
}

Status encode_params(const CodecParams& params, std::vector<std::byte>& out) noexcept {
    if (params.reserved != 0) {
        // `reserved` mirrors on-disk bytes 20..23 and is decode-only: it is
        // always zero in a block the codec produced, so encoding a non-zero
        // value would silently lose it.
        return Status::kInvalid;
    }
    try {
        out.assign(kCodecParamsSize, std::byte{0});
    } catch (const std::bad_alloc&) {
        return Status::kOutOfMemory;
    }
    write_params(params, out.data());
    return Status::kOk;
}

std::vector<std::byte> encode_params(const CodecParams& params) {
    if (params.reserved != 0) {
        throw std::invalid_argument("DGLZ parameter block: reserved must be zero");
    }
    std::vector<std::byte> out(kCodecParamsSize);
    write_params(params, out.data());
    return out;
}

Status decode_params(std::span<const std::byte> data, CodecParams& out) noexcept {
    if (data.size() < kCodecParamsSize) {
        return Status::kTruncated;
    }
    if (data.size() > kCodecParamsSize) {
        // v1 is exactly 24 bytes; a longer blob is not silently accepted.
        return Status::kInvalid;
    }

    CodecParams parsed;
    parsed.version = std::to_integer<std::uint8_t>(data[0]);
    if (parsed.version != kCodecParamsVersion) {
        // Version first: an unknown version may legitimately reuse the
        // reserved fields for something else.
        return Status::kUnsupported;
    }
    parsed.lanes = std::to_integer<std::uint8_t>(data[1]);
    parsed.rans_scale_bits = std::to_integer<std::uint8_t>(data[2]);
    parsed.flags = std::to_integer<std::uint8_t>(data[3]);
    parsed.segment_shift = std::to_integer<std::uint8_t>(data[4]);
    parsed.min_match = std::to_integer<std::uint8_t>(data[5]);
    if (digamma::codec::load_u16_le(data.data() + 6) != 0) {
        return Status::kInvalid;
    }
    parsed.substream_size = digamma::codec::load_u32_le(data.data() + 8);
    parsed.max_match = digamma::codec::load_u32_le(data.data() + 12);
    parsed.window = digamma::codec::load_u32_le(data.data() + 16);
    parsed.reserved = digamma::codec::load_u32_le(data.data() + 20);
    if (parsed.reserved != 0) {
        return Status::kInvalid;
    }

    if (!parsed.valid()) {
        return Status::kInvalid;
    }
    out = parsed;
    return Status::kOk;
}

}  // namespace digamma::codec::dglz
