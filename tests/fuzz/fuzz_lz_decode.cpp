// Fuzz target: the LZ reconstruction stage.
//
// The input is parsed into an LzHeader and six token streams (see
// fuzz_inputs.hpp) and handed to decode_from_streams(). The output size is
// clamped to one default block (4 MiB) because the decoder allocates the whole
// uncompressed block up front. Malformed streams throw LzException: that is
// the documented error path, not a crash, so it is caught here.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "digamma/codec/detail/lz/decoder.hpp"
#include "fuzz_entry.hpp"
#include "fuzz_inputs.hpp"

namespace {

constexpr std::uint32_t kMaxUncompressed = 4u << 20;  // one default block

}  // namespace

extern "C" int FUZZ_ENTRY(const std::uint8_t* data, std::size_t size) {
    const fuzz::LzInput input =
        fuzz::parse_lz_input(std::span<const std::byte>(reinterpret_cast<const std::byte*>(data), size),
                             kMaxUncompressed);
    try {
        const std::vector<std::byte> out =
            digamma::codec::lz::decode_from_streams(input.streams, input.header);
        std::size_t sink = 0;
        for (const std::byte value : out) {
            sink += std::to_integer<std::size_t>(value);
        }
        (void)sink;
    } catch (const digamma::codec::lz::LzException&) {
        // Expected for most inputs: the streams violate the format.
    }
    return 0;
}
