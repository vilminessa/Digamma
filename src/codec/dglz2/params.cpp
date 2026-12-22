#include "digamma/codec/dglz2/params.hpp"

#include <new>

#include "digamma/codec/detail/byte_io.hpp"

namespace digamma::codec::dglz2 {
namespace {

// Writes the 24-byte block into `out`; no allocation.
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
    out[6] = static_cast<std::byte>(params.lit_ctx_bits);
    out[7] = static_cast<std::byte>(params.rep_count);
    store_u32_le(out + 8, params.substream_size);
    store_u32_le(out + 12, params.max_match);
    store_u32_le(out + 16, params.window);
    out[20] = static_cast<std::byte>(params.parse_mode);
    out[21] = static_cast<std::byte>(params.dist_mode);
    // out[22..23] reserved
}

}  // namespace

bool CodecParams::valid() const noexcept {
    if (!is_supported_params_version(version)) {
        return false;
    }
    if (lanes == 0 || lanes > rans::kMaxLanes) {
        return false;
    }
    if (rans_scale_bits != kDefaultRansScaleBits) {
        return false;
    }
    if ((flags & kKnownFlags) != flags || (flags & kFlagLz) == 0) {
        return false;
    }
    if (segment_shift != 0 && segment_shift != kSegmentedShift) {
        return false;
    }
    if (min_match != kMinMatch) {
        return false;
    }
    // v3 reserves the wider range for order-1 contexts (not implemented yet);
    // v2 stays at the three bits its payload format defines.
    if (lit_ctx_bits > (version >= 3 ? 8 : kMaxLitCtxBits)) {
        return false;
    }
    if ((flags & kFlagLitCtx) == 0 && lit_ctx_bits != 0) {
        // The encoder always sets the flag when it writes contexts (params_of),
        // so this combination is not a valid parameter block.
        return false;
    }
    if ((flags & kFlagRep) != 0) {
        if (rep_count != kRepCount) {
            return false;
        }
    } else if (rep_count != 0) {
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
    if (parse_mode > 1) {
        return false;
    }
    return true;
}

Status encode_params(const CodecParams& params, std::vector<std::byte>& out) noexcept {
    try {
        out.assign(kCodecParamsSize, std::byte{0});
    } catch (const std::bad_alloc&) {
        return Status::kOutOfMemory;
    }
    write_params(params, out.data());
    return Status::kOk;
}

std::vector<std::byte> encode_params(const CodecParams& params) {
    std::vector<std::byte> out(kCodecParamsSize);
    write_params(params, out.data());
    return out;
}

Status decode_params(std::span<const std::byte> data, CodecParams& out) noexcept {
    if (data.size() < kCodecParamsSize) {
        return Status::kTruncated;
    }
    if (data.size() > kCodecParamsSize) {
        // The parameter block is exactly 24 bytes; a longer blob is not
        // silently accepted.
        return Status::kInvalid;
    }

    CodecParams parsed;
    parsed.version = std::to_integer<std::uint8_t>(data[0]);
    if (!is_supported_params_version(parsed.version)) {
        // Version first: an unknown version may reuse the other fields.
        return Status::kUnsupported;
    }
    parsed.lanes = std::to_integer<std::uint8_t>(data[1]);
    parsed.rans_scale_bits = std::to_integer<std::uint8_t>(data[2]);
    parsed.flags = std::to_integer<std::uint8_t>(data[3]);
    parsed.segment_shift = std::to_integer<std::uint8_t>(data[4]);
    parsed.min_match = std::to_integer<std::uint8_t>(data[5]);
    parsed.lit_ctx_bits = std::to_integer<std::uint8_t>(data[6]);
    parsed.rep_count = std::to_integer<std::uint8_t>(data[7]);
    parsed.substream_size = load_u32_le(data.data() + 8);
    parsed.max_match = load_u32_le(data.data() + 12);
    parsed.window = load_u32_le(data.data() + 16);
    parsed.parse_mode = std::to_integer<std::uint8_t>(data[20]);
    parsed.dist_mode = std::to_integer<std::uint8_t>(data[21]);
    if (load_u16_le(data.data() + 22) != 0) {
        return Status::kInvalid;
    }

    if ((parsed.flags & static_cast<std::uint8_t>(~kKnownFlags)) != 0) {
        // Unknown flag bits are a feature of a later version, not corruption.
        return Status::kUnsupported;
    }
    if (!parsed.valid()) {
        return Status::kInvalid;
    }
    if (parsed.dist_mode != 0) {
        // SLOT distances are reserved for a later version.
        return Status::kUnsupported;
    }
    out = parsed;
    return Status::kOk;
}

}  // namespace digamma::codec::dglz2
