// Equivalence of the two CPU encode paths: compress() running the entropy
// stage through the CPU reference backend behind the seam must produce the
// same payload as the direct path. The CUDA seam test covers the same property
// on a GPU, but it skips on CPU-only runners; this one always runs.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "dglz2_test_support.hpp"
#include "digamma/codec/dglz2/backend.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"

namespace {

using dglz2_test::compress;
using dglz2_test::Config;
using dglz2_test::Status;

void require_same_payload(digamma::codec::dglz2::Backend* backend,
                          std::span<const std::byte> data, const Config& config) {
    const auto direct = compress(data, config);
    REQUIRE_EQ(direct.status, Status::kOk);
    const auto seamed = compress(data, config, backend);
    REQUIRE_EQ(seamed.status, Status::kOk);
    REQUIRE(seamed.bytes == direct.bytes);
}

// The agreed matrix: every LIT context count, REP and adaptive on/off, single
// and segmented mode, one and several rANS lanes.
std::vector<Config> option_matrix() {
    std::vector<Config> out;
    for (std::uint8_t lit = 0; lit <= 3; ++lit) {
        for (const bool rep : {false, true}) {
            for (const bool adaptive : {false, true}) {
                for (const std::uint8_t shift : {std::uint8_t{0}, std::uint8_t{16}}) {
                    for (const std::uint32_t lanes : {1u, 8u}) {
                        Config config;
                        config.lit_ctx_bits = lit;
                        config.rep = rep;
                        config.adaptive = adaptive;
                        config.segment_shift = shift;
                        config.lanes = lanes;
                        out.push_back(config);
                    }
                }
            }
        }
    }
    return out;
}

}  // namespace

TEST(cpu_backend_payloads_match_direct_path) {
    const std::unique_ptr<digamma::codec::dglz2::Backend> backend =
        digamma::codec::dglz2::make_cpu_entropy_backend();
    REQUIRE(backend != nullptr);

    const std::vector<std::vector<std::byte>> corpora = {dglz2_test::text_bytes(5000),
                                                        dglz2_test::json_bytes()};
    for (const std::vector<std::byte>& data : corpora) {
        for (const Config& config : option_matrix()) {
            require_same_payload(backend.get(), data, config);
        }
    }
}

TEST(cpu_backend_order1_payloads_match_direct_path) {
    // Order-1 LIT contexts go through the seam's ContextModel, its dynamic
    // LitTables and the compact decoder model: the CPU backend must still
    // produce the direct path's payload byte for byte.
    const std::unique_ptr<digamma::codec::dglz2::Backend> backend =
        digamma::codec::dglz2::make_cpu_entropy_backend();
    REQUIRE(backend != nullptr);

    // 70 KiB so segment_shift 16 really splits the block, and both a default
    // and a reduced lane count (the seam carries lanes in the frame header).
    const std::vector<std::vector<std::byte>> corpora = {dglz2_test::text_bytes(70000),
                                                        dglz2_test::json_bytes()};
    for (const std::vector<std::byte>& data : corpora) {
        for (const std::uint8_t lit : {std::uint8_t{4}, std::uint8_t{8}}) {
            for (const bool sparse : {false, true}) {
                for (const std::uint8_t shift : {std::uint8_t{0}, std::uint8_t{16}}) {
                    for (const std::uint32_t lanes : {4u, 8u}) {
                        Config config;
                        config.lit_ctx_bits = lit;
                        config.rep = true;
                        config.adaptive = false;
                        config.segment_shift = shift;
                        config.lanes = lanes;
                        config.sparse_tables = sparse;
                        require_same_payload(backend.get(), data, config);
                    }
                }
            }
        }
    }
}

TEST(cpu_backend_multi_segment_payloads_match_direct_path) {
    const std::unique_ptr<digamma::codec::dglz2::Backend> backend =
        digamma::codec::dglz2::make_cpu_entropy_backend();
    REQUIRE(backend != nullptr);

    // Larger than one 64 KiB segment, so segment_shift 16 really splits the
    // block; a reduced matrix keeps the Debug run short.
    const std::vector<std::byte> data = dglz2_test::text_bytes(70000);
    for (const std::uint8_t lit : {std::uint8_t{0}, std::uint8_t{3}}) {
        for (const bool rep : {false, true}) {
            for (const bool adaptive : {false, true}) {
                for (const std::uint8_t shift : {std::uint8_t{0}, std::uint8_t{16}}) {
                    Config config;
                    config.lit_ctx_bits = lit;
                    config.rep = rep;
                    config.adaptive = adaptive;
                    config.segment_shift = shift;
                    config.lanes = 8;
                    require_same_payload(backend.get(), data, config);
                }
            }
        }
    }
}
