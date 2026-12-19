#include "digamma/codec/lz/decoder.hpp"

#include <cstring>
#include <span>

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

[[noreturn]] void fail(LzError error, const char* message) {
    throw LzException(error, message);
}

void require_read(ReadError error, const char* stream) {
    if (error == ReadError::kNone) {
        return;
    }
    if (error == ReadError::kTruncated) {
        throw LzException(LzError::kTruncated, std::string(stream) + " stream is truncated");
    }
    throw LzException(LzError::kInvalidValue, std::string(stream) + " stream holds an invalid value");
}

}  // namespace

std::vector<std::byte> decode_from_streams(const LzStreams& streams, const LzHeader& header,
                                           const DecodeOptions& options) {
    const uint32_t n = header.uncompressed_size;
    std::vector<std::byte> out;
    out.reserve(n);

    StreamReader lit(streams.view(StreamIndex::kLit));
    StreamReader ll(streams.view(StreamIndex::kLl));
    StreamReader ml(streams.view(StreamIndex::kMl));
    StreamReader d0(streams.view(StreamIndex::kD0));
    StreamReader d1(streams.view(StreamIndex::kD1));
    StreamReader d2(streams.view(StreamIndex::kD2));

    uint32_t pos = 0;
    while (pos < n) {
        uint32_t literal_count = 0;
        require_read(ll.read_value(literal_count), "LL");
        if (static_cast<uint64_t>(pos) + literal_count > n) {
            fail(LzError::kSizeMismatch, "literal run overruns the block");
        }
        std::span<const std::byte> literals;
        require_read(lit.read_bytes(literal_count, literals), "LIT");
        out.insert(out.end(), literals.begin(), literals.end());
        pos += literal_count;
        if (pos == n) {
            break;  // the trailing literal run (possibly empty) ended the block
        }

        uint32_t matchlen_code = 0;
        require_read(ml.read_value(matchlen_code), "ML");
        const uint64_t length64 = static_cast<uint64_t>(matchlen_code) + kMinMatch;
        if (length64 > 0xFFFFFFFFull) {
            fail(LzError::kInvalidValue, "match length overflows 32 bits");
        }
        const uint32_t length = static_cast<uint32_t>(length64);

        uint8_t b0 = 0;
        uint8_t b1 = 0;
        uint8_t b2 = 0;
        require_read(d0.read_byte(b0), "D0");
        require_read(d1.read_byte(b1), "D1");
        require_read(d2.read_byte(b2), "D2");
        const uint32_t dcode = static_cast<uint32_t>(b0) | (static_cast<uint32_t>(b1) << 8) |
                               (static_cast<uint32_t>(b2) << 16);
        // distance is dcode + 1, so it is never 0: dcode 0xFFFFFF is 16 MiB.
        const uint32_t distance = dcode + 1;
        if (distance > pos) {
            fail(LzError::kDistanceOutOfRange, "match distance is larger than the output so far");
        }
        if (distance > options.max_window) {
            fail(LzError::kWindowExceeded, "match distance is larger than the allowed window");
        }
        if (length > n - pos) {
            fail(LzError::kLengthExceeded, "match is longer than the remaining block");
        }

        const std::size_t old_size = out.size();
        out.resize(old_size + length);
        if (distance >= length) {
            std::memcpy(out.data() + old_size, out.data() + old_size - distance, length);
        } else {
            // Overlapping copy: each byte depends on one written earlier.
            for (uint32_t index = 0; index < length; ++index) {
                out[old_size + index] = out[old_size + index - distance];
            }
        }
        pos += length;
    }

    if (!lit.exhausted() || !ll.exhausted() || !ml.exhausted() || !d0.exhausted() || !d1.exhausted() ||
        !d2.exhausted()) {
        fail(LzError::kTrailingData, "token streams were not fully consumed");
    }
    return out;
}

}  // namespace digamma::codec::lz
