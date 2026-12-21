// Target registry for the replay driver.
//
// Each harness is compiled with FUZZ_ENTRY=Fuzz<Name>, so every entry point
// below has C linkage and a unique name.

#include "fuzz_targets.hpp"

extern "C" int FuzzFormatReader(const std::uint8_t*, std::size_t);
extern "C" int FuzzDglzDecompress(const std::uint8_t*, std::size_t);
extern "C" int FuzzDglz2Decode(const std::uint8_t*, std::size_t);
extern "C" int FuzzLzDecode(const std::uint8_t*, std::size_t);
extern "C" int FuzzRansFrame(const std::uint8_t*, std::size_t);
extern "C" int FuzzUleb128(const std::uint8_t*, std::size_t);
extern "C" int FuzzLzHeader(const std::uint8_t*, std::size_t);
extern "C" int FuzzMediaPayload(const std::uint8_t*, std::size_t);
extern "C" int FuzzStream(const std::uint8_t*, std::size_t);

namespace fuzz {
namespace {

constexpr Target kTargets[] = {
    {"dglz_decompress", &FuzzDglzDecompress},
    {"dglz2_decode", &FuzzDglz2Decode},
    {"format_reader", &FuzzFormatReader},
    {"lz_decode", &FuzzLzDecode},
    {"lz_header", &FuzzLzHeader},
    {"media_payload", &FuzzMediaPayload},
    {"rans_frame", &FuzzRansFrame},
    {"stream", &FuzzStream},
    {"uleb128", &FuzzUleb128},
};

}  // namespace

std::span<const Target> targets() {
    return kTargets;
}

}  // namespace fuzz
