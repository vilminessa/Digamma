// Fuzz target: the two LEB128 parsers (util::decode_varint and the LZ layer's
// decode_uleb128). Both entry points are exercised: the one-shot decoder and
// the offset-advancing decoder walked over the whole input.

#include <cstddef>
#include <cstdint>
#include <span>

#include "digamma/codec/detail/lz/varint.hpp"
#include "digamma/codec/lz/common.hpp"
#include "digamma/util/varint.hpp"
#include "fuzz_entry.hpp"

extern "C" int FUZZ_ENTRY(const std::uint8_t* data, std::size_t size) {
    const std::span<const std::byte> bytes(reinterpret_cast<const std::byte*>(data), size);
    (void)digamma::util::decode_varint(bytes);

    // Consume the input value by value; a decoder that refuses to advance ends
    // the loop, so the walk is bounded by the input size.
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const std::size_t before = offset;
        (void)digamma::util::decode_varint(bytes, offset);
        if (offset == before) {
            break;
        }
    }

    offset = 0;
    while (offset < bytes.size()) {
        const digamma::codec::lz::VarintDecode decoded = digamma::codec::lz::decode_uleb128(bytes, offset);
        if (!decoded.ok()) {
            break;
        }
    }
    return 0;
}
