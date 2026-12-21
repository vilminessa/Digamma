// Property test for the shared match copy: the fast path must be byte-for-byte
// identical to the naive LZ copy (dst[i] = dst[i - distance], in order) for
// random (data, distance, length) triples, including overlapping matches and
// matches that end exactly at the block boundary. The whole block is compared,
// so a write past the end of the match is caught as well.

#include <cstddef>
#include <cstdint>
#include <sstream>
#include <string>
#include <vector>

#include "digamma/codec/detail/lz/copy_match.hpp"
#include "test.hpp"

namespace {

using digamma::codec::lz::copy_match;

// xorshift32: deterministic, no <random> implementation differences.
struct Rng {
    std::uint32_t state;

    std::uint32_t next() {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return state;
    }

    // Uniform-enough value in [low, high] (inclusive; high >= low).
    std::uint32_t range(std::uint32_t low, std::uint32_t high) {
        return low + next() % (high - low + 1);
    }
};

// The specification: byte-by-byte, so every read sees the writes before it.
void naive_copy(std::byte* dst, std::uint32_t distance, std::uint32_t length) {
    for (std::uint32_t index = 0; index < length; ++index) {
        dst[index] = dst[static_cast<std::ptrdiff_t>(index) - static_cast<std::ptrdiff_t>(distance)];
    }
}

std::vector<std::byte> random_block(Rng& rng, std::uint32_t size) {
    std::vector<std::byte> block(size);
    for (std::byte& byte : block) {
        byte = static_cast<std::byte>(rng.next() & 0xFFu);
    }
    return block;
}

void check_case(const std::vector<std::byte>& block, std::uint32_t position, std::uint32_t distance,
                std::uint32_t length) {
    std::vector<std::byte> fast = block;
    std::vector<std::byte> slow = block;
    copy_match(fast.data() + position, distance, length);
    naive_copy(slow.data() + position, distance, length);
    for (std::size_t index = 0; index < fast.size(); ++index) {
        if (fast[index] != slow[index]) {
            std::ostringstream detail;
            detail << "position=" << position << " distance=" << distance << " length=" << length
                   << " block=" << block.size() << ": first difference at byte " << index;
            digamma::test::fail(__FILE__, __LINE__, "fast == naive", detail.str());
        }
    }
}

}  // namespace

TEST(copy_match_exhaustive_small_blocks) {
    // Every position, distance and length for blocks up to 11 bytes: covers
    // all combinations of short periods, overlaps and exact ends.
    for (std::uint32_t size = 1; size <= 11; ++size) {
        Rng rng{size * 2654435761u + 1u};
        const std::vector<std::byte> block = random_block(rng, size);
        for (std::uint32_t position = 1; position <= size; ++position) {
            for (std::uint32_t distance = 1; distance <= position; ++distance) {
                for (std::uint32_t length = 0; length <= size - position; ++length) {
                    check_case(block, position, distance, length);
                }
            }
        }
    }
}

TEST(copy_match_matches_naive_on_random_cases) {
    // Block sizes around every wide-path boundary (8/16/32/64/128), positions
    // anywhere in the block, lengths biased towards the loop boundaries, the
    // end of the block and one past a full period.
    constexpr std::uint32_t kBoundarySizes[] = {1,  2,  3,  4,  5,  7,  8,  9,  15, 16,
                                               17, 23, 24, 25, 31, 32, 33, 63, 64, 65,
                                               127, 128, 129, 255, 256, 257, 1023};
    Rng rng{0x12345678u};
    for (int round = 0; round < 4000; ++round) {
        const std::uint32_t size =
            round % 4 == 0 ? kBoundarySizes[static_cast<std::size_t>(round / 4) % std::size(kBoundarySizes)]
                           : rng.range(1, 512);
        const std::vector<std::byte> block = random_block(rng, size);
        const std::uint32_t position = rng.range(1, size);
        const std::uint32_t distance = rng.range(1, position);
        const std::uint32_t remaining = size - position;
        std::uint32_t length = 0;
        switch (round % 8) {
            case 0:
                length = remaining;  // ends exactly at the block boundary
                break;
            case 1:
                length = distance < remaining ? distance : remaining;  // one full period
                break;
            case 2:
                length = distance + 1 < remaining ? distance + 1 : remaining;
                break;
            case 3:
                length = remaining < 8 ? remaining : 8;
                break;
            case 4:
                length = remaining < 16 ? remaining : 16;
                break;
            case 5:
                length = remaining < 17 ? remaining : 17;
                break;
            default:
                length = rng.range(0, remaining);
                break;
        }
        check_case(block, position, distance, length);
    }
}

TEST(copy_match_long_matches) {
    // Long overlapping matches for every period class: memset (1), u64 pattern
    // replication (2..7), 8-byte wild copy (8..15) and 16-byte wild copy (16
    // and up). Distances 256+ also cross the prefetch threshold; every match
    // runs to the end of the block.
    Rng rng{0xC0FFEEu};
    constexpr std::uint32_t kSize = 200000;
    const std::vector<std::byte> block = random_block(rng, kSize);
    constexpr std::uint32_t kPosition = 100000;
    for (const std::uint32_t distance : {1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 15u, 16u, 17u, 255u,
                                        256u, 257u, 4096u, 99999u}) {
        check_case(block, kPosition, distance, kSize - kPosition);
    }
    // Lengths around the switch between the 16-byte wild copy and the
    // doubling memcpy (kLongMatchLength).
    for (const std::uint32_t distance : {8u, 16u, 100u, 256u}) {
        for (const std::uint32_t length : {120u, 127u, 128u, 129u, 136u, 1000u}) {
            check_case(block, kPosition, distance, length);
        }
    }
}

TEST(copy_match_source_at_block_start) {
    // distance == position: the source starts at byte 0 of the block.
    Rng rng{0x5EEDu};
    for (const std::uint32_t size : {16u, 33u, 256u}) {
        const std::vector<std::byte> block = random_block(rng, size);
        check_case(block, size, size, 0);
        check_case(block, size / 2, size / 2, size / 2);
    }
}
