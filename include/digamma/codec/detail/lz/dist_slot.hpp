#pragma once

// Distance slot coding (LZMA-style log scheme) for LZ distance values.
//
// This is a pure encoding/decoding utility used by future distance-coding
// formats (e.g. a P3 slot+extra+aligned codec). It is not wired into the
// current DGLZ/DGLZ2 block formats.
//
// Scheme (48 slots, indices 0..47), covering 1-based distances 1..2^24
// (16 MiB), which is the maximum representable DGLZ2 distance (dcode
// 0xFFFFFF -> distance 16 MiB):
//
//   slot 0..3:  distance = slot + 1            (0 extra bits)
//   slot >= 4:  extra_bits = (slot >> 1) - 1
//               base       = ((2 | (slot & 1)) << extra_bits) + 1  (1-based)
//               distance   = base + extra,  extra in [0, 2^extra_bits)
//
// This is the standard LZMA position-slot mapping applied to 1-based
// distances (d0 = distance - 1 uses the LZMA slot formula), limited to 24
// significant bits so the full 16 MiB DGLZ2 window is representable.

#include <cstddef>
#include <cstdint>

namespace digamma::codec::lz {

inline constexpr std::uint32_t kDistSlotMinDistance = 1;
inline constexpr std::uint32_t kDistSlotMaxDistance = 16u * 1024u * 1024u;  // 2^24
inline constexpr std::uint8_t kDistSlotCount = 48;  // slots 0..47
inline constexpr std::uint8_t kDistSlotMaxSlot = kDistSlotCount - 1;

struct DistanceSlotCode {
    std::uint8_t slot = 0;
    std::uint8_t extra_bits = 0;
    std::uint32_t base = 0;   // 1-based distance base for the slot
    std::uint32_t extra = 0;  // extra-bit value, 0 <= extra < 2^extra_bits
};

struct DistanceSlotEncodeResult {
    bool ok = false;
    DistanceSlotCode code{};
};

struct DistanceSlotDecodeResult {
    bool ok = false;
    std::uint32_t distance = 0;
};

[[nodiscard]] constexpr bool is_valid_distance(std::uint32_t distance) noexcept {
    return distance >= kDistSlotMinDistance && distance <= kDistSlotMaxDistance;
}

[[nodiscard]] constexpr bool is_valid_dist_slot(std::uint8_t slot) noexcept {
    return slot < kDistSlotCount;
}

// Number of extra bits for a slot. Slots 0..3 have no extra bits.
[[nodiscard]] constexpr std::uint8_t dist_slot_extra_bits(std::uint8_t slot) noexcept {
    if (slot < 4) {
        return 0;
    }
    return static_cast<std::uint8_t>((slot >> 1) - 1);
}

// 1-based base distance for a slot (the distance when extra == 0).
[[nodiscard]] constexpr std::uint32_t dist_slot_base(std::uint8_t slot) noexcept {
    if (slot < 4) {
        return static_cast<std::uint32_t>(slot) + 1;
    }
    const std::uint8_t extra_bits = dist_slot_extra_bits(slot);
    const std::uint32_t base0 = (static_cast<std::uint32_t>(2) | static_cast<std::uint32_t>(slot & 1u))
                                << extra_bits;
    return base0 + 1;
}

// Encodes a 1-based distance into (slot, extra_bits, base, extra).
// Returns ok=false for distance 0 or distance > 16 MiB.
[[nodiscard]] constexpr DistanceSlotEncodeResult encode_distance_slot(std::uint32_t distance) noexcept {
    if (!is_valid_distance(distance)) {
        return DistanceSlotEncodeResult{};
    }

    const std::uint32_t d0 = distance - 1;  // 0-based
    if (d0 < 4) {
        return DistanceSlotEncodeResult{
            true,
            DistanceSlotCode{static_cast<std::uint8_t>(d0), 0, distance, 0},
        };
    }

    // Highest set bit index of d0 (d0 >= 4, so >= 2).
    std::uint32_t highest = 31;
    while ((d0 >> highest) == 0) {
        --highest;
    }
    // LZMA position-slot formula: slot = (highest * 2) + ((d0 >> (highest-1)) & 1)
    const std::uint8_t slot = static_cast<std::uint8_t>((highest * 2) + ((d0 >> (highest - 1)) & 1u));
    const std::uint8_t extra_bits = static_cast<std::uint8_t>(highest - 1);
    const std::uint32_t mask = (static_cast<std::uint32_t>(1) << extra_bits) - 1u;
    const std::uint32_t extra = d0 & mask;
    const std::uint32_t base = (d0 - extra) + 1;

    return DistanceSlotEncodeResult{true, DistanceSlotCode{slot, extra_bits, base, extra}};
}

// Decodes (slot, extra) into a 1-based distance.
// Returns ok=false for invalid slot or extra value that does not fit the
// slot's extra-bit width / produces an out-of-range distance.
[[nodiscard]] constexpr DistanceSlotDecodeResult decode_distance_slot(std::uint8_t slot,
                                                                      std::uint32_t extra) noexcept {
    if (!is_valid_dist_slot(slot)) {
        return DistanceSlotDecodeResult{};
    }
    const std::uint8_t extra_bits = dist_slot_extra_bits(slot);
    if (extra_bits < 32) {
        const std::uint32_t limit = static_cast<std::uint32_t>(1) << extra_bits;
        if (extra >= limit) {
            return DistanceSlotDecodeResult{};
        }
    }

    const std::uint32_t base = dist_slot_base(slot);
    const std::uint32_t distance = base + extra;
    if (!is_valid_distance(distance)) {
        return DistanceSlotDecodeResult{};
    }
    return DistanceSlotDecodeResult{true, distance};
}

}  // namespace digamma::codec::lz
