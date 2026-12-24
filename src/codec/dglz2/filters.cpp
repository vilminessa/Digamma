#include "digamma/codec/detail/dglz2/filters.hpp"

#include <cstdint>

namespace digamma::codec::dglz2 {
namespace {

using Byte = std::uint8_t;

[[nodiscard]] Byte to_byte(std::byte value) noexcept {
    return std::to_integer<Byte>(value);
}

[[nodiscard]] std::byte from_byte(Byte value) noexcept {
    return static_cast<std::byte>(value);
}

void copy_input(std::span<const std::byte> in, std::span<std::byte> out) noexcept {
    for (std::size_t index = 0; index < in.size(); ++index) {
        out[index] = in[index];
    }
}

// Every filter splits the input into count = size / width whole elements and
// a tail of size % width leftover bytes, and only ever reads [0, size) of the
// input and writes [0, size) of the output.

}  // namespace

void shuffle_forward(std::span<const std::byte> in, std::span<std::byte> out, std::size_t width) noexcept {
    if (width == 0) {
        copy_input(in, out);
        return;
    }
    const std::size_t count = in.size() / width;
    // count == 0 means in.size() < width: every byte is tail, so the plane
    // loop is skipped and in.data() + plane is never formed.
    if (count != 0) {
        for (std::size_t plane = 0; plane < width; ++plane) {
            std::byte* const dst = out.data() + plane * count;
            const std::byte* const src = in.data() + plane;
            for (std::size_t element = 0; element < count; ++element) {
                dst[element] = src[element * width];
            }
        }
    }
    for (std::size_t index = count * width; index < in.size(); ++index) {
        out[index] = in[index];
    }
}

void shuffle_inverse(std::span<const std::byte> in, std::span<std::byte> out, std::size_t width) noexcept {
    if (width == 0) {
        copy_input(in, out);
        return;
    }
    const std::size_t count = in.size() / width;
    for (std::size_t element = 0; element < count; ++element) {
        std::byte* const dst = out.data() + element * width;
        const std::byte* const src = in.data() + element;
        for (std::size_t plane = 0; plane < width; ++plane) {
            dst[plane] = src[plane * count];
        }
    }
    for (std::size_t index = count * width; index < in.size(); ++index) {
        out[index] = in[index];
    }
}

void delta_forward(std::span<const std::byte> in, std::span<std::byte> out, std::size_t width) noexcept {
    if (width == 0) {
        copy_input(in, out);
        return;
    }
    const std::size_t head = width < in.size() ? width : in.size();
    for (std::size_t index = 0; index < head; ++index) {
        out[index] = in[index];
    }
    for (std::size_t index = width; index < in.size(); ++index) {
        out[index] = from_byte(static_cast<Byte>(to_byte(in[index]) - to_byte(in[index - width])));
    }
}

void delta_inverse(std::span<const std::byte> in, std::span<std::byte> out, std::size_t width) noexcept {
    if (width == 0) {
        copy_input(in, out);
        return;
    }
    const std::size_t head = width < in.size() ? width : in.size();
    for (std::size_t index = 0; index < head; ++index) {
        out[index] = in[index];
    }
    for (std::size_t index = width; index < in.size(); ++index) {
        // The byte one element back has just been reconstructed.
        out[index] = from_byte(static_cast<Byte>(to_byte(in[index]) + to_byte(out[index - width])));
    }
}

// The compositions are done in one pass: element e of plane b is
// in[e * width + b] combined with in[(e - 1) * width + b], so no intermediate
// delta buffer is needed. The tail is folded into its lane like the plain
// delta/xor, then copied after the planes like the plain shuffle.

void delta_shuffle_forward(std::span<const std::byte> in, std::span<std::byte> out, std::size_t width) noexcept {
    if (width == 0) {
        copy_input(in, out);
        return;
    }
    const std::size_t count = in.size() / width;
    if (count != 0) {
        for (std::size_t plane = 0; plane < width; ++plane) {
            std::byte* const dst = out.data() + plane * count;
            Byte previous = 0;  // the byte before the first element is zero
            for (std::size_t element = 0; element < count; ++element) {
                const Byte current = to_byte(in[element * width + plane]);
                dst[element] = from_byte(static_cast<Byte>(current - previous));
                previous = current;
            }
        }
    }
    for (std::size_t index = count * width; index < in.size(); ++index) {
        const Byte previous = index >= width ? to_byte(in[index - width]) : Byte{0};
        out[index] = from_byte(static_cast<Byte>(to_byte(in[index]) - previous));
    }
}

void delta_shuffle_inverse(std::span<const std::byte> in, std::span<std::byte> out, std::size_t width) noexcept {
    if (width == 0) {
        copy_input(in, out);
        return;
    }
    const std::size_t count = in.size() / width;
    if (count != 0) {
        for (std::size_t plane = 0; plane < width; ++plane) {
            const std::byte* const src = in.data() + plane * count;
            Byte accumulator = 0;
            for (std::size_t element = 0; element < count; ++element) {
                accumulator = static_cast<Byte>(accumulator + to_byte(src[element]));
                out[element * width + plane] = from_byte(accumulator);
            }
        }
    }
    for (std::size_t index = count * width; index < in.size(); ++index) {
        const Byte previous = index >= width ? to_byte(out[index - width]) : Byte{0};
        out[index] = from_byte(static_cast<Byte>(to_byte(in[index]) + previous));
    }
}

void xor_shuffle_forward(std::span<const std::byte> in, std::span<std::byte> out, std::size_t width) noexcept {
    if (width == 0) {
        copy_input(in, out);
        return;
    }
    const std::size_t count = in.size() / width;
    if (count != 0) {
        for (std::size_t plane = 0; plane < width; ++plane) {
            std::byte* const dst = out.data() + plane * count;
            Byte previous = 0;
            for (std::size_t element = 0; element < count; ++element) {
                const Byte current = to_byte(in[element * width + plane]);
                dst[element] = from_byte(static_cast<Byte>(current ^ previous));
                previous = current;
            }
        }
    }
    for (std::size_t index = count * width; index < in.size(); ++index) {
        const Byte previous = index >= width ? to_byte(in[index - width]) : Byte{0};
        out[index] = from_byte(static_cast<Byte>(to_byte(in[index]) ^ previous));
    }
}

void xor_shuffle_inverse(std::span<const std::byte> in, std::span<std::byte> out, std::size_t width) noexcept {
    if (width == 0) {
        copy_input(in, out);
        return;
    }
    const std::size_t count = in.size() / width;
    if (count != 0) {
        for (std::size_t plane = 0; plane < width; ++plane) {
            const std::byte* const src = in.data() + plane * count;
            Byte accumulator = 0;
            for (std::size_t element = 0; element < count; ++element) {
                accumulator ^= to_byte(src[element]);
                out[element * width + plane] = from_byte(accumulator);
            }
        }
    }
    for (std::size_t index = count * width; index < in.size(); ++index) {
        const Byte previous = index >= width ? to_byte(out[index - width]) : Byte{0};
        out[index] = from_byte(static_cast<Byte>(to_byte(in[index]) ^ previous));
    }
}

}  // namespace digamma::codec::dglz2
