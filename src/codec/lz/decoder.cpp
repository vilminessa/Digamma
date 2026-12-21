#include "digamma/codec/detail/lz/decoder.hpp"

#include <algorithm>
#include <cstring>
#include <span>
#include <stdexcept>

#include "digamma/codec/detail/lz/varint.hpp"
#include "digamma/codec/lz/common.hpp"

namespace digamma::codec::lz {
namespace {

enum class ReadError {
    kNone,
    kTruncated,
    kInvalid,
};

// Sequential reader over one already entropy-decoded stream.
class StreamReader {
public:
    explicit StreamReader(std::span<const std::byte> data) noexcept : data_(data) {}

    [[nodiscard]] bool exhausted() const noexcept { return cursor_ == data_.size(); }

    ReadError read_byte(uint8_t& out) noexcept {
        if (cursor_ >= data_.size()) {
            return ReadError::kTruncated;
        }
        out = std::to_integer<uint8_t>(data_[cursor_++]);
        return ReadError::kNone;
    }

    ReadError read_bytes(std::size_t count, std::span<const std::byte>& out) noexcept {
        if (count > data_.size() - cursor_) {
            return ReadError::kTruncated;
        }
        out = data_.subspan(cursor_, count);
        cursor_ += count;
        return ReadError::kNone;
    }

    // Decodes one LL/ML value: a byte below 255, or 0xFF followed by the
    // canonical LEB128 of (value - 255).
    ReadError read_value(uint32_t& out) noexcept {
        uint8_t first = 0;
        const ReadError first_error = read_byte(first);
        if (first_error != ReadError::kNone) {
            return first_error;
        }
        if (first < 255) {
            out = first;
            return ReadError::kNone;
        }
        const VarintDecode decoded = decode_uleb128(data_, cursor_);
        if (decoded.error == VarintError::kTruncated) {
            return ReadError::kTruncated;
        }
        if (!decoded.ok()) {
            return ReadError::kInvalid;
        }
        const uint64_t total = 255ull + decoded.value;
        if (total > 0xFFFFFFFFull) {
            return ReadError::kInvalid;
        }
        out = static_cast<uint32_t>(total);
        return ReadError::kNone;
    }

private:
    std::span<const std::byte> data_;
    std::size_t cursor_ = 0;
};

[[nodiscard]] LzError from_read_error(ReadError error) noexcept {
    return error == ReadError::kTruncated ? LzError::kTruncated : LzError::kInvalidValue;
}

// Copies length bytes from distance bytes back into dst. The block is already
// sized, so nothing is zero-filled here: non-overlapping matches use memcpy,
// overlapping ones repeat the already written period by doubling.
void copy_match(std::byte* dst, uint32_t distance, uint32_t length) noexcept {
    if (distance == 1) {
        std::memset(dst, std::to_integer<int>(dst[-1]), length);
        return;
    }
    if (distance >= length) {
        std::memcpy(dst, dst - distance, length);
        return;
    }
    std::memcpy(dst, dst - distance, distance);
    uint32_t written = distance;
    while (written < length) {
        // The written prefix is periodic with period `distance`, so copying
        // from its start doubles the valid region each step.
        const uint32_t chunk = std::min(written, length - written);
        std::memcpy(dst + written, dst, chunk);
        written += chunk;
    }
}

// Shared reconstruction core: writes exactly header.uncompressed_size bytes
// into `out` and reports the first format violation. Never allocates.
LzError decode_core(const LzStreams& streams, const LzHeader& header, const DecodeOptions& options,
                    std::byte* out) noexcept {
    const uint32_t n = header.uncompressed_size;

    StreamReader lit(streams.view(StreamIndex::kLit));
    StreamReader ll(streams.view(StreamIndex::kLl));
    StreamReader ml(streams.view(StreamIndex::kMl));
    StreamReader d0(streams.view(StreamIndex::kD0));
    StreamReader d1(streams.view(StreamIndex::kD1));
    StreamReader d2(streams.view(StreamIndex::kD2));

    uint32_t pos = 0;
    while (pos < n) {
        uint32_t literal_count = 0;
        const ReadError ll_error = ll.read_value(literal_count);
        if (ll_error != ReadError::kNone) {
            return from_read_error(ll_error);
        }
        if (static_cast<uint64_t>(pos) + literal_count > n) {
            return LzError::kSizeMismatch;
        }
        std::span<const std::byte> literals;
        const ReadError lit_error = lit.read_bytes(literal_count, literals);
        if (lit_error != ReadError::kNone) {
            return from_read_error(lit_error);
        }
        if (literal_count > 0) {
            std::memcpy(out + pos, literals.data(), literal_count);
        }
        pos += literal_count;
        if (pos == n) {
            break;  // the trailing literal run (possibly empty) ended the block
        }

        uint32_t matchlen_code = 0;
        const ReadError ml_error = ml.read_value(matchlen_code);
        if (ml_error != ReadError::kNone) {
            return from_read_error(ml_error);
        }
        const uint64_t length64 = static_cast<uint64_t>(matchlen_code) + kMinMatch;
        if (length64 > 0xFFFFFFFFull) {
            return LzError::kInvalidValue;
        }
        const uint32_t length = static_cast<uint32_t>(length64);

        uint8_t b0 = 0;
        uint8_t b1 = 0;
        uint8_t b2 = 0;
        const ReadError d0_error = d0.read_byte(b0);
        if (d0_error != ReadError::kNone) {
            return from_read_error(d0_error);
        }
        const ReadError d1_error = d1.read_byte(b1);
        if (d1_error != ReadError::kNone) {
            return from_read_error(d1_error);
        }
        const ReadError d2_error = d2.read_byte(b2);
        if (d2_error != ReadError::kNone) {
            return from_read_error(d2_error);
        }
        const uint32_t dcode = static_cast<uint32_t>(b0) | (static_cast<uint32_t>(b1) << 8) |
                               (static_cast<uint32_t>(b2) << 16);
        // distance is dcode + 1, so it is never 0: dcode 0xFFFFFF is 16 MiB.
        const uint32_t distance = dcode + 1;
        if (distance > pos) {
            return LzError::kDistanceOutOfRange;
        }
        if (distance > options.max_window) {
            return LzError::kWindowExceeded;
        }
        if (length > n - pos) {
            return LzError::kLengthExceeded;
        }
        copy_match(out + pos, distance, length);
        pos += length;
    }

    if (!lit.exhausted() || !ll.exhausted() || !ml.exhausted() || !d0.exhausted() || !d1.exhausted() ||
        !d2.exhausted()) {
        return LzError::kTrailingData;
    }
    return LzError::kNone;
}

[[nodiscard]] const char* error_text(LzError error) noexcept {
    switch (error) {
        case LzError::kNone:
            return "no error";
        case LzError::kTruncated:
            return "token stream is truncated";
        case LzError::kInvalidValue:
            return "token stream holds an invalid value";
        case LzError::kDistanceOutOfRange:
            return "match distance is larger than the output so far";
        case LzError::kWindowExceeded:
            return "match distance is larger than the allowed window";
        case LzError::kLengthExceeded:
            return "match is longer than the remaining block";
        case LzError::kSizeMismatch:
            return "literal run overruns the block";
        case LzError::kTrailingData:
            return "token streams were not fully consumed";
    }
    return "unknown LZ error";
}

}  // namespace

std::vector<std::byte> decode_from_streams(const LzStreams& streams, const LzHeader& header,
                                           const DecodeOptions& options) {
    if (options.max_window == 0 || options.max_window > kMaxWindow) {
        throw std::invalid_argument("LZ decode: max_window must be in [1, kMaxWindow]");
    }
    const uint32_t n = header.uncompressed_size;
    std::vector<std::byte> out(n);
    const LzError error = decode_core(streams, header, options, out.data());
    if (error != LzError::kNone) {
        throw LzException(error, error_text(error));
    }
    return out;
}

LzError decode_from_streams_into(const LzStreams& streams, const LzHeader& header,
                                 const DecodeOptions& options, std::span<std::byte> out) noexcept {
    if (out.size() != header.uncompressed_size) {
        return LzError::kSizeMismatch;
    }
    if (options.max_window == 0 || options.max_window > kMaxWindow) {
        return LzError::kInvalidValue;
    }
    return decode_core(streams, header, options, out.data());
}

}  // namespace digamma::codec::lz
