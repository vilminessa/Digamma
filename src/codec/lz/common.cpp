#include "digamma/codec/detail/lz/varint.hpp"
#include "digamma/codec/lz/common.hpp"

namespace digamma::codec::lz {

void append_lz_value(std::vector<std::byte>& out, uint32_t value) {
    if (value < 255) {
        out.push_back(static_cast<std::byte>(static_cast<uint8_t>(value)));
        return;
    }
    out.push_back(static_cast<std::byte>(255));
    uint32_t rest = value - 255;
    while (rest >= 0x80) {
        out.push_back(static_cast<std::byte>(static_cast<uint8_t>((rest & 0x7Fu) | 0x80u)));
        rest >>= 7;
    }
    out.push_back(static_cast<std::byte>(static_cast<uint8_t>(rest)));
}

}  // namespace digamma::codec::lz
