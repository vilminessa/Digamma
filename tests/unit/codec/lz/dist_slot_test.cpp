#include <cstddef>
#include <cstdint>
#include <vector>

#include "digamma/codec/detail/lz/dist_slot.hpp"
#include "test.hpp"

namespace {

using digamma::codec::lz::decode_distance_slot;
using digamma::codec::lz::dist_slot_base;
using digamma::codec::lz::dist_slot_extra_bits;
using digamma::codec::lz::DistanceSlotCode;
using digamma::codec::lz::encode_distance_slot;
using digamma::codec::lz::is_valid_dist_slot;
using digamma::codec::lz::is_valid_distance;
using digamma::codec::lz::kDistSlotCount;
using digamma::codec::lz::kDistSlotMaxDistance;
using digamma::codec::lz::kDistSlotMaxSlot;
using digamma::codec::lz::kDistSlotMinDistance;

void expect_encode(std::uint32_t distance, std::uint8_t slot, std::uint8_t extra_bits, std::uint32_t base,
                   std::uint32_t extra) {
    const auto encoded = encode_distance_slot(distance);
    REQUIRE(encoded.ok);
    REQUIRE_EQ(encoded.code.slot, slot);
    REQUIRE_EQ(encoded.code.extra_bits, extra_bits);
    REQUIRE_EQ(encoded.code.base, base);
    REQUIRE_EQ(encoded.code.extra, extra);
    REQUIRE_EQ(encoded.code.base + encoded.code.extra, distance);

    const auto decoded = decode_distance_slot(slot, extra);
    REQUIRE(decoded.ok);
    REQUIRE_EQ(decoded.distance, distance);
}

void expect_roundtrip(std::uint32_t distance) {
    const auto encoded = encode_distance_slot(distance);
    REQUIRE(encoded.ok);
    REQUIRE(is_valid_dist_slot(encoded.code.slot));
    REQUIRE_EQ(encoded.code.extra_bits, dist_slot_extra_bits(encoded.code.slot));
    REQUIRE_EQ(encoded.code.base, dist_slot_base(encoded.code.slot));
    REQUIRE(encoded.code.extra < (static_cast<std::uint32_t>(1) << encoded.code.extra_bits) ||
            encoded.code.extra_bits == 0);
    REQUIRE_EQ(encoded.code.base + encoded.code.extra, distance);

    const auto decoded = decode_distance_slot(encoded.code.slot, encoded.code.extra);
    REQUIRE(decoded.ok);
    REQUIRE_EQ(decoded.distance, distance);
}

}  // namespace

TEST(dist_slot_constants_cover_16mib) {
    REQUIRE_EQ(kDistSlotMinDistance, 1u);
    REQUIRE_EQ(kDistSlotMaxDistance, 16u * 1024u * 1024u);
    REQUIRE_EQ(kDistSlotCount, static_cast<std::uint8_t>(48));
    REQUIRE_EQ(kDistSlotMaxSlot, static_cast<std::uint8_t>(47));
}

TEST(dist_slot_rejects_out_of_range_distance) {
    REQUIRE(!is_valid_distance(0));
    REQUIRE(!is_valid_distance(kDistSlotMaxDistance + 1));
    REQUIRE(!is_valid_distance(0xFFFFFFFFu));

    const auto zero = encode_distance_slot(0);
    REQUIRE(!zero.ok);

    const auto over = encode_distance_slot(kDistSlotMaxDistance + 1);
    REQUIRE(!over.ok);

    const auto max_u32 = encode_distance_slot(0xFFFFFFFFu);
    REQUIRE(!max_u32.ok);
}

TEST(dist_slot_rejects_invalid_decode_inputs) {
    const auto bad_slot = decode_distance_slot(kDistSlotCount, 0);
    REQUIRE(!bad_slot.ok);

    const auto bad_slot_ff = decode_distance_slot(0xFF, 0);
    REQUIRE(!bad_slot_ff.ok);

    // Extra value too wide for the slot (slot 0 has 0 extra bits).
    const auto bad_extra_slot0 = decode_distance_slot(0, 1);
    REQUIRE(!bad_extra_slot0.ok);

    // Slot 4 has 1 extra bit, so extra=2 is invalid.
    const auto bad_extra_slot4 = decode_distance_slot(4, 2);
    REQUIRE(!bad_extra_slot4.ok);

    // Slot 47 has 22 extra bits, so extra at bit 22 is invalid.
    const auto bad_extra_slot47 = decode_distance_slot(47, (static_cast<std::uint32_t>(1) << 22));
    REQUIRE(!bad_extra_slot47.ok);
}

TEST(dist_slot_direct_slots_match_distance_minus_one) {
    expect_encode(1, 0, 0, 1, 0);
    expect_encode(2, 1, 0, 2, 0);
    expect_encode(3, 2, 0, 3, 0);
    expect_encode(4, 3, 0, 4, 0);
}

TEST(dist_slot_boundaries_and_representatives) {
    // Slot 4/5 (1 extra bit): distances 5..8
    expect_encode(5, 4, 1, 5, 0);
    expect_encode(6, 4, 1, 5, 1);
    expect_encode(7, 5, 1, 7, 0);
    expect_encode(8, 5, 1, 7, 1);

    // Slot 6/7 (2 extra bits): distances 9..16
    expect_encode(9, 6, 2, 9, 0);
    expect_encode(12, 6, 2, 9, 3);
    expect_encode(13, 7, 2, 13, 0);
    expect_encode(16, 7, 2, 13, 3);

    // Representative powers-of-two / around boundaries.
    expect_encode(17, 8, 3, 17, 0);
    expect_encode(31, 9, 3, 25, 6);
    expect_encode(32, 9, 3, 25, 7);
    expect_encode(33, 10, 4, 33, 0);
    expect_encode(65, 12, 5, 65, 0);
    expect_encode(129, 14, 6, 129, 0);
    expect_encode(257, 16, 7, 257, 0);
    expect_encode(513, 18, 8, 513, 0);
    expect_encode(1025, 20, 9, 1025, 0);

    // 16 MiB window edge (max DGLZ2 distance).
    expect_encode(kDistSlotMaxDistance, 47, 22, 12582913u, 4194303u);
}

TEST(dist_slot_roundtrip_all_small_distances) {
    // Exhaustive over a range that covers the first many slots and typical
    // LZ distances.
    for (std::uint32_t distance = 1; distance <= 131072; ++distance) {
        expect_roundtrip(distance);
    }
}

TEST(dist_slot_roundtrip_slot_boundaries) {
    // For every slot, check base, base+1 (if any), last, and a mid value.
    for (std::uint8_t slot = 0; slot < kDistSlotCount; ++slot) {
        const std::uint8_t extra_bits = dist_slot_extra_bits(slot);
        const std::uint32_t base = dist_slot_base(slot);
        const std::uint32_t max_extra = (extra_bits == 0) ? 0u : ((static_cast<std::uint32_t>(1) << extra_bits) - 1u);

        const std::vector<std::uint32_t> extras = {
            0u,
            1u < max_extra ? 1u : max_extra,
            max_extra / 2u,
            max_extra,
        };

        for (const std::uint32_t extra : extras) {
            if (extra > max_extra) {
                continue;
            }
            const std::uint32_t distance = base + extra;
            REQUIRE(is_valid_distance(distance));

            const auto encoded = encode_distance_slot(distance);
            REQUIRE(encoded.ok);
            REQUIRE_EQ(encoded.code.slot, slot);
            REQUIRE_EQ(encoded.code.extra_bits, extra_bits);
            REQUIRE_EQ(encoded.code.base, base);
            REQUIRE_EQ(encoded.code.extra, extra);

            const auto decoded = decode_distance_slot(slot, extra);
            REQUIRE(decoded.ok);
            REQUIRE_EQ(decoded.distance, distance);
        }
    }
}

TEST(dist_slot_roundtrip_selected_large_distances) {
    // Powers of two and neighbors across the full 24-bit range.
    for (std::uint32_t bit = 0; bit <= 24; ++bit) {
        const std::uint32_t pow2 = (bit == 24) ? kDistSlotMaxDistance : (static_cast<std::uint32_t>(1) << bit);
        for (std::uint32_t delta = 0; delta <= 4; ++delta) {
            if (pow2 > delta && is_valid_distance(pow2 - delta)) {
                expect_roundtrip(pow2 - delta);
            }
            if (is_valid_distance(pow2 + delta)) {
                expect_roundtrip(pow2 + delta);
            }
        }
    }

    // A few hand-picked large values.
    const std::uint32_t samples[] = {
        100000u, 262144u, 524288u, 1048576u, 3u * 1024u * 1024u,
        8u * 1024u * 1024u, 15u * 1024u * 1024u, kDistSlotMaxDistance - 1, kDistSlotMaxDistance,
    };
    for (const std::uint32_t distance : samples) {
        expect_roundtrip(distance);
    }
}

TEST(dist_slot_full_range_monotonic_slot_boundaries) {
    // Slot bases must be contiguous and cover the whole range without gaps.
    std::uint32_t expected_base = 1;
    for (std::uint8_t slot = 0; slot < kDistSlotCount; ++slot) {
        const std::uint32_t base = dist_slot_base(slot);
        REQUIRE_EQ(base, expected_base);
        const std::uint8_t extra_bits = dist_slot_extra_bits(slot);
        const std::uint32_t span = (extra_bits == 32) ? 0xFFFFFFFFu : (static_cast<std::uint32_t>(1) << extra_bits);
        expected_base = base + span;
    }
    // The slot table covers exactly 1..2^24.
    REQUIRE_EQ(expected_base, kDistSlotMaxDistance + 1);
}
