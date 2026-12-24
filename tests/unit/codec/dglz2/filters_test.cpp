// Reversible numeric pre-filters: exhaustive round trips over lengths 0..64,
// fixed-seed random lengths and widths, known vectors (byte-plane split of an
// f64 sine, delta wrap-around), the composition identities against a two-step
// definition and the width boundaries.

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <vector>

#include "dglz2_test_support.hpp"
#include "digamma/codec/detail/dglz2/filters.hpp"

namespace {

using digamma::codec::dglz2::delta_forward;
using digamma::codec::dglz2::delta_inverse;
using digamma::codec::dglz2::delta_shuffle_forward;
using digamma::codec::dglz2::delta_shuffle_inverse;
using digamma::codec::dglz2::shuffle_forward;
using digamma::codec::dglz2::shuffle_inverse;
using digamma::codec::dglz2::xor_shuffle_forward;
using digamma::codec::dglz2::xor_shuffle_inverse;

using dglz2_test::random_bytes;

using Filter = void (*)(std::span<const std::byte>, std::span<std::byte>, std::size_t);

struct FilterPair {
    Filter forward;
    Filter inverse;
};

const FilterPair kFilterPairs[] = {
    {shuffle_forward, shuffle_inverse},
    {delta_forward, delta_inverse},
    {delta_shuffle_forward, delta_shuffle_inverse},
    {xor_shuffle_forward, xor_shuffle_inverse},
};

constexpr std::size_t kWidths[] = {1, 2, 4, 8};

std::byte from_u8(unsigned value) {
    return static_cast<std::byte>(value);
}

unsigned to_u8(std::byte value) {
    return std::to_integer<unsigned>(value);
}

std::vector<std::byte> byte_vector(std::initializer_list<unsigned> values) {
    std::vector<std::byte> out;
    out.reserve(values.size());
    for (const unsigned value : values) {
        out.push_back(from_u8(value));
    }
    return out;
}

// Compares as hex so a failure prints both buffers.
void require_same_bytes(std::span<const std::byte> actual, std::span<const std::byte> expected) {
    REQUIRE_EQ(dglz2_test::to_hex(actual), dglz2_test::to_hex(expected));
}

// Forward into a larger, sentinel-filled buffer (the bytes past the input size
// must stay untouched), then inverse and compare with the original.
void require_roundtrip(const FilterPair& pair, std::span<const std::byte> data, std::size_t width) {
    constexpr std::byte kSentinel{0xA5};
    std::vector<std::byte> filtered(data.size() + 3, kSentinel);
    pair.forward(data, filtered, width);
    for (std::size_t index = data.size(); index < filtered.size(); ++index) {
        REQUIRE_EQ(filtered[index], kSentinel);
    }
    std::vector<std::byte> restored(data.size(), std::byte{0x5A});
    pair.inverse(std::span<const std::byte>(filtered.data(), data.size()), restored, width);
    require_same_bytes(restored, data);
}

void require_all_roundtrips(std::span<const std::byte> data, std::size_t width) {
    for (const FilterPair& pair : kFilterPairs) {
        require_roundtrip(pair, data, width);
    }
}

std::vector<std::byte> pattern_bytes(std::size_t count, unsigned even, unsigned odd) {
    std::vector<std::byte> out(count);
    for (std::size_t index = 0; index < count; ++index) {
        out[index] = from_u8(index % 2 == 0 ? even : odd);
    }
    return out;
}

// Reference xor filters: xor has no exported primitive of its own, only the
// compositions, so the plain xor is defined here to check them against.
std::vector<std::byte> xor_reference_forward(std::span<const std::byte> data, std::size_t width) {
    std::vector<std::byte> out(data.size());
    for (std::size_t index = 0; index < data.size(); ++index) {
        const unsigned previous = index >= width ? to_u8(data[index - width]) : 0u;
        out[index] = from_u8(to_u8(data[index]) ^ previous);
    }
    return out;
}

std::vector<std::byte> xor_reference_inverse(std::span<const std::byte> data, std::size_t width) {
    std::vector<std::byte> out(data.size());
    for (std::size_t index = 0; index < data.size(); ++index) {
        const unsigned previous = index >= width ? to_u8(out[index - width]) : 0u;
        out[index] = from_u8(to_u8(data[index]) ^ previous);
    }
    return out;
}

}  // namespace

TEST(roundtrip_every_length_up_to_64) {
    for (std::size_t length = 0; length <= 64; ++length) {
        const std::vector<std::byte> data =
            random_bytes(length, static_cast<std::uint32_t>(length * 2654435761u + 17u));
        for (const std::size_t width : kWidths) {
            require_all_roundtrips(data, width);
        }
    }
}

TEST(roundtrip_random_lengths_and_widths) {
    std::uint32_t state = 0x1234ABCDu;
    const auto next = [&state]() -> std::uint32_t {
        state = state * 1664525u + 1013904223u;
        return state;
    };
    for (int trial = 0; trial < 128; ++trial) {
        const std::size_t length = next() % 3000;
        // Any width >= 1 works; 3/5/6/7 exercise the generic index math.
        const std::size_t width = 1 + next() % 8;
        const std::vector<std::byte> data = random_bytes(length, next());
        require_all_roundtrips(data, width);
    }
}

TEST(width_boundaries) {
    for (const std::size_t width : kWidths) {
        const std::size_t lengths[] = {width - 1, width, width + 1};
        for (const std::size_t length : lengths) {
            const std::vector<std::byte> data = random_bytes(length, static_cast<std::uint32_t>(width * 31 + length));
            require_all_roundtrips(data, width);
        }
    }
}

TEST(width_zero_is_the_identity) {
    const std::vector<std::byte> data = random_bytes(19, 3);
    for (const FilterPair& pair : kFilterPairs) {
        std::vector<std::byte> filtered(data.size(), std::byte{0});
        pair.forward(data, filtered, 0);
        require_same_bytes(filtered, data);
        std::vector<std::byte> restored(data.size(), std::byte{0});
        pair.inverse(data, restored, 0);
        require_same_bytes(restored, data);
    }
}

TEST(empty_input_is_a_no_op) {
    const std::vector<std::byte> empty;
    std::byte sentinel{0x77};
    const std::span<std::byte> out(&sentinel, 1);
    for (const FilterPair& pair : kFilterPairs) {
        pair.forward(empty, out, 8);
        REQUIRE_EQ(sentinel, std::byte{0x77});
        pair.inverse(empty, out, 8);
        REQUIRE_EQ(sentinel, std::byte{0x77});
    }
}

TEST(extreme_byte_values_roundtrip) {
    const std::vector<std::vector<std::byte>> patterns = {
        std::vector<std::byte>(37, std::byte{0x00}),
        std::vector<std::byte>(37, std::byte{0xFF}),
        pattern_bytes(37, 0x00, 0xFF),
        pattern_bytes(37, 0x80, 0x7F),
    };
    for (const std::vector<std::byte>& data : patterns) {
        for (const std::size_t width : kWidths) {
            require_all_roundtrips(data, width);
        }
    }
}

TEST(shuffle_known_vectors) {
    // Two u32 elements: plane b gathers byte b of both.
    const std::vector<std::byte> data = byte_vector({0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08});
    std::vector<std::byte> filtered(data.size());
    shuffle_forward(data, filtered, 4);
    require_same_bytes(filtered, byte_vector({0x01, 0x05, 0x02, 0x06, 0x03, 0x07, 0x04, 0x08}));
}

TEST(shuffle_tail_known_vector) {
    // 10 bytes = two u32 elements plus a 2-byte tail: the tail stays verbatim
    // after the planes.
    const std::vector<std::byte> data = byte_vector({1, 2, 3, 4, 5, 6, 7, 8, 9, 10});
    std::vector<std::byte> filtered(data.size());
    shuffle_forward(data, filtered, 4);
    require_same_bytes(filtered, byte_vector({1, 5, 2, 6, 3, 7, 4, 8, 9, 10}));
    std::vector<std::byte> restored(data.size());
    shuffle_inverse(filtered, restored, 4);
    require_same_bytes(restored, data);
}

TEST(shuffle_is_identity_below_two_elements) {
    // count <= 1: each plane holds the single element's byte, so the output
    // equals the input (the tail is copied anyway).
    for (const std::size_t width : kWidths) {
        for (const std::size_t length : {width - 1, width}) {
            const std::vector<std::byte> data = random_bytes(length, 5);
            std::vector<std::byte> filtered(data.size(), std::byte{0});
            shuffle_forward(data, filtered, width);
            require_same_bytes(filtered, data);
        }
    }
}

TEST(shuffle_separates_f64_sine_planes) {
    // Eight doubles in [0.5, 1): the sign/exponent bytes are identical, so
    // after the split plane 7 and the top nibble of plane 6 are constant while
    // the low mantissa plane varies - the separation the filter exists for.
    std::vector<std::byte> data;
    for (int index = 0; index < 8; ++index) {
        const double value = 0.75 + 0.1 * std::sin(static_cast<double>(index));
        const std::uint64_t bits = std::bit_cast<std::uint64_t>(value);
        for (int byte = 0; byte < 8; ++byte) {
            data.push_back(from_u8(static_cast<unsigned>((bits >> (8 * byte)) & 0xFFu)));
        }
    }
    std::vector<std::byte> filtered(data.size());
    shuffle_forward(data, filtered, 8);
    const std::size_t count = data.size() / 8;
    for (std::size_t element = 0; element < count; ++element) {
        REQUIRE_EQ(to_u8(filtered[7 * count + element]), 0x3Fu);
        REQUIRE_EQ(to_u8(filtered[6 * count + element]) & 0xF0u, 0xE0u);
    }
    bool varies = false;
    for (std::size_t element = 1; element < count; ++element) {
        varies = varies || filtered[element] != filtered[0];
    }
    REQUIRE(varies);
}

TEST(delta_known_vectors) {
    {
        const std::vector<std::byte> data = byte_vector({1, 2, 3, 4, 5, 6, 7, 8});
        std::vector<std::byte> filtered(data.size());
        delta_forward(data, filtered, 4);
        require_same_bytes(filtered, byte_vector({1, 2, 3, 4, 4, 4, 4, 4}));
    }
    {
        // Wrap-around: 0 - 1 == 0xFF, and the inverse wraps back to 0.
        const std::vector<std::byte> data = byte_vector({0x01, 0x00, 0xFF});
        std::vector<std::byte> filtered(data.size());
        delta_forward(data, filtered, 1);
        require_same_bytes(filtered, byte_vector({0x01, 0xFF, 0xFF}));
        std::vector<std::byte> restored(data.size());
        delta_inverse(filtered, restored, 1);
        require_same_bytes(restored, data);
    }
    {
        // The tail continues its lane: byte 4 deltas against byte 0.
        const std::vector<std::byte> data = byte_vector({0x10, 0x20, 0x30, 0x40, 0x15});
        std::vector<std::byte> filtered(data.size());
        delta_forward(data, filtered, 4);
        require_same_bytes(filtered, byte_vector({0x10, 0x20, 0x30, 0x40, 0x05}));
    }
}

TEST(delta_zeroes_constant_elements) {
    const std::vector<std::byte> data(24, std::byte{0xAB});
    std::vector<std::byte> filtered(data.size());
    delta_forward(data, filtered, 4);
    // The first element is unchanged, the rest of the body is zero.
    require_same_bytes(std::span<const std::byte>(filtered).first(4), std::vector<std::byte>(4, std::byte{0xAB}));
    require_same_bytes(std::span<const std::byte>(filtered).subspan(4), std::vector<std::byte>(20, std::byte{0}));
}

TEST(composition_known_vectors) {
    const std::vector<std::byte> data = byte_vector({1, 2, 3, 4, 5, 6, 7, 8});
    {
        std::vector<std::byte> filtered(data.size());
        delta_shuffle_forward(data, filtered, 4);
        // delta: 1 2 3 4 4 4 4 4, then the planes: 1 4 | 2 4 | 3 4 | 4 4.
        require_same_bytes(filtered, byte_vector({1, 4, 2, 4, 3, 4, 4, 4}));
        std::vector<std::byte> restored(data.size());
        delta_shuffle_inverse(filtered, restored, 4);
        require_same_bytes(restored, data);
    }
    {
        std::vector<std::byte> filtered(data.size());
        xor_shuffle_forward(data, filtered, 4);
        // xor: 1 2 3 4 4 4 4 0C, then the planes: 1 4 | 2 4 | 3 4 | 4 0C.
        require_same_bytes(filtered, byte_vector({1, 4, 2, 4, 3, 4, 4, 0x0C}));
        std::vector<std::byte> restored(data.size());
        xor_shuffle_inverse(filtered, restored, 4);
        require_same_bytes(restored, data);
    }
}

TEST(compositions_match_the_two_step_definition) {
    for (const std::size_t length : {std::size_t{0}, std::size_t{1}, std::size_t{3}, std::size_t{8}, std::size_t{9},
                                     std::size_t{17}, std::size_t{64}, std::size_t{65}, std::size_t{257}}) {
        const std::vector<std::byte> data = random_bytes(length, static_cast<std::uint32_t>(length + 99));
        for (const std::size_t width : kWidths) {
            const std::size_t size = data.size();
            std::vector<std::byte> shuffled(size);

            // delta -> shuffle, forward and inverse.
            std::vector<std::byte> delta_wire(size);
            delta_forward(data, delta_wire, width);
            shuffle_forward(delta_wire, shuffled, width);
            std::vector<std::byte> composed(size);
            delta_shuffle_forward(data, composed, width);
            require_same_bytes(composed, shuffled);
            std::vector<std::byte> unshuffled(size);
            std::vector<std::byte> undone(size);
            shuffle_inverse(shuffled, unshuffled, width);
            delta_inverse(unshuffled, undone, width);
            delta_shuffle_inverse(shuffled, composed, width);
            require_same_bytes(composed, undone);

            // xor -> shuffle against the reference xor.
            const std::vector<std::byte> xorred = xor_reference_forward(data, width);
            shuffle_forward(xorred, shuffled, width);
            xor_shuffle_forward(data, composed, width);
            require_same_bytes(composed, shuffled);
            shuffle_inverse(shuffled, unshuffled, width);
            const std::vector<std::byte> xor_undone = xor_reference_inverse(unshuffled, width);
            xor_shuffle_inverse(shuffled, composed, width);
            require_same_bytes(composed, xor_undone);
        }
    }
}

TEST(filters_are_deterministic_and_fully_overwrite_the_output) {
    const std::vector<std::byte> data = random_bytes(101, 0xBEEFu);
    for (const FilterPair& pair : kFilterPairs) {
        std::vector<std::byte> zeros(data.size(), std::byte{0x00});
        std::vector<std::byte> ones(data.size(), std::byte{0xFF});
        pair.forward(data, zeros, 4);
        pair.forward(data, ones, 4);
        require_same_bytes(zeros, ones);
    }
}
