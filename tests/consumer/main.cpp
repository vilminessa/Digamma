// Shared consumer program: it is compiled twice - once against the installed
// package (find_package) and once against the source tree
// (add_subdirectory) - and only uses the public codec API.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string_view>
#include <vector>

#include "digamma/codec/dglz.hpp"
#include "digamma/version.hpp"

// Supplied by the parent build from its project() version, so the header is
// checked against an independent value instead of against itself.
#ifndef DIGAMMA_EXPECTED_VERSION_STRING
#error "DIGAMMA_EXPECTED_VERSION_STRING must be defined by the build"
#endif

namespace {

bool check(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "consumer check failed: %s\n", what);
    }
    return condition;
}

// Deterministic, only partly compressible input: text repeated with a noise
// tail, big enough that a compressed payload has a real header and streams.
std::vector<std::byte> make_input() {
    constexpr std::string_view kText = "Digamma embeds the codec, one block per call. ";
    std::vector<std::byte> out;
    out.reserve(4096);
    std::uint32_t state = 0x12345678u;
    while (out.size() < 4096) {
        for (const char character : kText) {
            out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(character)));
        }
        state = state * 1664525u + 1013904223u;
        out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(state >> 24)));
    }
    return out;
}

}  // namespace

int main() {
    using namespace digamma::codec;

    bool ok = true;

    // The generated version header is part of the installed package and must
    // agree with the version the parent project was configured with.
    ok = check(std::string_view(digamma::kVersion) == std::string_view(DIGAMMA_EXPECTED_VERSION_STRING),
               "digamma::kVersion matches the project version") &&
         ok;
    ok = check(std::string_view(DIGAMMA_VERSION_STRING) == std::string_view(DIGAMMA_EXPECTED_VERSION_STRING),
               "digamma/version.hpp macros match the project version") &&
         ok;

    const std::vector<std::byte> input = make_input();
    const auto input_size = static_cast<std::uint32_t>(input.size());

    // 1. DGLZ compress -> decompress round trip.
    {
        const dglz::Result compressed = dglz::compress(input);
        ok = check(compressed.ok(), "dglz::compress") && ok;
        if (compressed.ok()) {
            const dglz::Result decompressed = dglz::decompress(compressed.bytes, input_size);
            ok = check(decompressed.ok(), "dglz::decompress") && ok;
            ok = check(decompressed.bytes == input, "dglz round trip") && ok;
        }
    }

    // 2. DGLZ params encode -> decode.
    {
        const dglz::CodecParams params;
        std::vector<std::byte> serialized;
        ok = check(dglz::encode_params(params, serialized) == Status::kOk, "dglz::encode_params") && ok;
        ok = check(serialized.size() == dglz::kCodecParamsSize, "dglz params are 24 bytes") && ok;
        dglz::CodecParams decoded;
        ok = check(dglz::decode_params(serialized, decoded) == Status::kOk, "dglz::decode_params") && ok;
        ok = check(decoded.version == params.version && decoded.lanes == params.lanes &&
                       decoded.segment_shift == params.segment_shift,
                   "dglz params survive the round trip") &&
             ok;
    }

    // 3. DGLZ2 compress -> params_of -> decompress.
    {
        const dglz2::Config config;
        const dglz2::Result compressed = dglz2::compress(input, config);
        ok = check(compressed.ok(), "dglz2::compress") && ok;
        if (compressed.ok()) {
            const dglz2::CodecParams params = dglz2::params_of(config);
            const dglz2::Result decompressed = dglz2::decompress(compressed.bytes, input_size, params);
            ok = check(decompressed.ok(), "dglz2::decompress") && ok;
            ok = check(decompressed.bytes == input, "dglz2 round trip") && ok;
        }
    }

    // 4. A truncated payload is rejected instead of being decoded.
    {
        const dglz::Result compressed = dglz::compress(input);
        ok = check(compressed.ok(), "compress for the truncation case") && ok;
        if (compressed.ok()) {
            const std::span<const std::byte> truncated(compressed.bytes.data(), compressed.bytes.size() / 2);
            const dglz::Result decompressed = dglz::decompress(truncated, input_size);
            ok = check(!decompressed.ok(), "truncated payload is rejected") && ok;
        }
    }

    if (ok) {
        std::printf("consumer: all checks passed (Digamma %s)\n", DIGAMMA_VERSION_STRING);
    }
    return ok ? 0 : 1;
}
