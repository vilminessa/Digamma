#include "digamma/codec/dglz/params.hpp"

#include "byte_io.hpp"

namespace digamma::codec::dglz {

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
    return true;
}

std::vector<std::byte> encode_params(const CodecParams& params) {
    std::vector<std::byte> out(kCodecParamsSize, std::byte{0});
    out[0] = static_cast<std::byte>(params.version);
    out[1] = static_cast<std::byte>(params.lanes);
    out[2] = static_cast<std::byte>(params.rans_scale_bits);
    out[3] = static_cast<std::byte>(params.flags);
    out[4] = static_cast<std::byte>(params.segment_shift);
    out[5] = static_cast<std::byte>(params.min_match);
    // out[6..7] reserved0
    detail::store_u32_le(out.data() + 8, params.substream_size);
    detail::store_u32_le(out.data() + 12, params.max_match);
    detail::store_u32_le(out.data() + 16, params.window);
    // out[20..23] reserved1
    return out;
}

Status decode_params(std::span<const std::byte> data, CodecParams& out) noexcept {
    if (data.size() < kCodecParamsSize) {
        return Status::kTruncated;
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
    if (detail::load_u16_le(data.data() + 6) != 0) {
        return Status::kInvalid;
    }
    parsed.substream_size = detail::load_u32_le(data.data() + 8);
    parsed.max_match = detail::load_u32_le(data.data() + 12);
    parsed.window = detail::load_u32_le(data.data() + 16);
    if (detail::load_u32_le(data.data() + 20) != 0) {
        return Status::kInvalid;
    }

    if (!parsed.valid()) {
        return Status::kInvalid;
    }
    out = parsed;
    return Status::kOk;
}

}  // namespace digamma::codec::dglz
