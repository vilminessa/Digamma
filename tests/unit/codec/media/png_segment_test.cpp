#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "digamma/codec/media/media.hpp"
#include "compress_internal.hpp"
#include "payload.hpp"
#include "png_segment.hpp"
#include "test.hpp"

namespace {

using digamma::codec::Status;
namespace dglz2 = digamma::codec::dglz2;
using namespace digamma::codec::media;
using namespace digamma::codec::media::detail;

struct ImageFormat {
    std::uint8_t color;
    std::uint8_t depth;
};

std::uint32_t crc32(std::span<const std::byte> data) {
    std::uint32_t crc = 0xFFFFFFFFu;
    for (const std::byte value : data) {
        crc ^= std::to_integer<std::uint8_t>(value);
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1u) != 0 ? 0xEDB88320u : 0u);
        }
    }
    return ~crc;
}

void append_be32(std::vector<std::byte>& out, std::uint32_t value) {
    out.push_back(static_cast<std::byte>((value >> 24) & 0xFFu));
    out.push_back(static_cast<std::byte>((value >> 16) & 0xFFu));
    out.push_back(static_cast<std::byte>((value >> 8) & 0xFFu));
    out.push_back(static_cast<std::byte>(value & 0xFFu));
}

void append_chunk(std::vector<std::byte>& out, std::string_view type,
                  std::span<const std::byte> data, bool corrupt_crc = false) {
    append_be32(out, static_cast<std::uint32_t>(data.size()));
    const std::size_t crc_start = out.size();
    for (const char c : type) {
        out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(c)));
    }
    out.insert(out.end(), data.begin(), data.end());
    std::uint32_t crc = crc32(std::span<const std::byte>(out).subspan(crc_start));
    if (corrupt_crc) {
        crc ^= 1u;
    }
    append_be32(out, crc);
}

std::uint8_t channels(std::uint8_t color) {
    switch (color) {
        case 0:
        case 3:
            return 1;
        case 2:
            return 3;
        case 4:
            return 2;
        default:
            return 4;
    }
}

std::uint8_t paeth(std::uint8_t a, std::uint8_t b, std::uint8_t c) {
    const int p = static_cast<int>(a) + b - c;
    const int pa = std::abs(p - a);
    const int pb = std::abs(p - b);
    const int pc = std::abs(p - c);
    if (pa <= pb && pa <= pc) {
        return a;
    }
    return pb <= pc ? b : c;
}

std::vector<std::byte> make_scanlines(ImageFormat format, std::uint32_t width,
                                      std::uint32_t height, bool adam7) {
    constexpr std::array<std::uint32_t, 7> x0{0, 4, 0, 2, 0, 1, 0};
    constexpr std::array<std::uint32_t, 7> y0{0, 0, 4, 0, 2, 0, 1};
    constexpr std::array<std::uint32_t, 7> dx{8, 8, 4, 4, 2, 2, 1};
    constexpr std::array<std::uint32_t, 7> dy{8, 8, 8, 4, 4, 2, 2};
    std::vector<std::byte> raw;
    const std::uint8_t pass_count = adam7 ? 7 : 1;
    for (std::uint8_t pass = 0; pass < pass_count; ++pass) {
        const std::uint32_t sx = adam7 ? x0[pass] : 0;
        const std::uint32_t sy = adam7 ? y0[pass] : 0;
        const std::uint32_t stepx = adam7 ? dx[pass] : 1;
        const std::uint32_t stepy = adam7 ? dy[pass] : 1;
        const std::uint32_t pass_width =
            width <= sx ? 0 : (width - sx + stepx - 1) / stepx;
        const std::uint32_t pass_height =
            height <= sy ? 0 : (height - sy + stepy - 1) / stepy;
        if (pass_width == 0 || pass_height == 0) {
            continue;
        }
        const std::size_t row_size =
            (static_cast<std::size_t>(pass_width) * channels(format.color) * format.depth + 7) /
            8;
        const std::size_t bpp = std::max<std::size_t>(
            1, (static_cast<std::size_t>(channels(format.color)) * format.depth + 7) / 8);
        std::vector<std::byte> previous(row_size, std::byte{0});
        for (std::uint32_t row = 0; row < pass_height; ++row) {
            std::vector<std::byte> pixels(row_size);
            for (std::size_t i = 0; i < row_size; ++i) {
                pixels[i] = static_cast<std::byte>((i * 13 + row * 7 + pass * 19) & 0xFF);
            }
            const std::uint8_t filter = static_cast<std::uint8_t>((row + pass) % 5);
            raw.push_back(static_cast<std::byte>(filter));
            for (std::size_t i = 0; i < row_size; ++i) {
                const std::uint8_t value = std::to_integer<std::uint8_t>(pixels[i]);
                const std::uint8_t left =
                    i >= bpp ? std::to_integer<std::uint8_t>(pixels[i - bpp]) : 0;
                const std::uint8_t up = std::to_integer<std::uint8_t>(previous[i]);
                const std::uint8_t up_left =
                    i >= bpp ? std::to_integer<std::uint8_t>(previous[i - bpp]) : 0;
                std::uint8_t predictor = 0;
                switch (filter) {
                    case 1:
                        predictor = left;
                        break;
                    case 2:
                        predictor = up;
                        break;
                    case 3:
                        predictor = static_cast<std::uint8_t>(
                            (static_cast<unsigned>(left) + up) / 2);
                        break;
                    case 4:
                        predictor = paeth(left, up, up_left);
                        break;
                    default:
                        break;
                }
                raw.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(value - predictor)));
            }
            previous = std::move(pixels);
        }
    }
    return raw;
}

std::vector<std::byte> stored_zlib(std::span<const std::byte> raw, std::size_t block_size) {
    std::vector<std::byte> out{std::byte{0x78}, std::byte{0x01}};
    std::uint32_t a = 1;
    std::uint32_t b = 0;
    std::size_t cursor = 0;
    do {
        const std::size_t count = std::min(block_size, raw.size() - cursor);
        const bool final = cursor + count == raw.size();
        out.push_back(static_cast<std::byte>(final ? 1 : 0));
        const auto len = static_cast<std::uint16_t>(count);
        const auto nlen = static_cast<std::uint16_t>(~len);
        out.push_back(static_cast<std::byte>(len & 0xFFu));
        out.push_back(static_cast<std::byte>((len >> 8) & 0xFFu));
        out.push_back(static_cast<std::byte>(nlen & 0xFFu));
        out.push_back(static_cast<std::byte>((nlen >> 8) & 0xFFu));
        out.insert(out.end(), raw.begin() + static_cast<std::ptrdiff_t>(cursor),
                   raw.begin() + static_cast<std::ptrdiff_t>(cursor + count));
        for (std::size_t i = cursor; i < cursor + count; ++i) {
            a = (a + std::to_integer<std::uint8_t>(raw[i])) % 65521;
            b = (b + a) % 65521;
        }
        cursor += count;
    } while (cursor < raw.size());
    append_be32(out, (b << 16) | a);
    return out;
}

std::vector<std::byte> make_png(ImageFormat format, bool adam7,
                                bool apng = false, bool corrupt_crc = false,
                                std::uint32_t width = 9, std::uint32_t height = 7,
                                std::size_t idat_chunk_size = 11) {
    std::vector<std::byte> png{
        std::byte{0x89}, std::byte{'P'}, std::byte{'N'}, std::byte{'G'},
        std::byte{0x0D}, std::byte{0x0A}, std::byte{0x1A}, std::byte{0x0A}};
    std::vector<std::byte> ihdr;
    append_be32(ihdr, width);
    append_be32(ihdr, height);
    ihdr.push_back(static_cast<std::byte>(format.depth));
    ihdr.push_back(static_cast<std::byte>(format.color));
    ihdr.insert(ihdr.end(), {std::byte{0}, std::byte{0},
                             static_cast<std::byte>(adam7 ? 1 : 0)});
    append_chunk(png, "IHDR", ihdr);
    if (format.color == 3) {
        constexpr std::array<std::byte, 6> palette{
            std::byte{0}, std::byte{0}, std::byte{0},
            std::byte{0xFF}, std::byte{0x80}, std::byte{0x20}};
        append_chunk(png, "PLTE", palette);
    }
    constexpr std::array<std::byte, 5> text{
        std::byte{'k'}, std::byte{0}, std::byte{'v'}, std::byte{0xFE}, std::byte{0x10}};
    append_chunk(png, "tEXt", text);
    if (apng) {
        constexpr std::array<std::byte, 8> actl{};
        append_chunk(png, "acTL", actl);
    }
    const std::vector<std::byte> raw = make_scanlines(format, width, height, adam7);
    const std::vector<std::byte> zlib = stored_zlib(raw, 7);  // split rows and DEFLATE blocks
    for (std::size_t offset = 0; offset < zlib.size();) {
        const std::size_t count = std::min(idat_chunk_size, zlib.size() - offset);
        append_chunk(png, "IDAT",
                     std::span<const std::byte>(zlib).subspan(offset, count),
                     corrupt_crc && offset == 0);
        offset += count;
    }
    append_chunk(png, "tEXt", text);
    append_chunk(png, "IEND", {});
    return png;
}

std::uint32_t read_be32(std::span<const std::byte> bytes, std::size_t offset) {
    return (std::to_integer<std::uint32_t>(bytes[offset]) << 24) |
           (std::to_integer<std::uint32_t>(bytes[offset + 1]) << 16) |
           (std::to_integer<std::uint32_t>(bytes[offset + 2]) << 8) |
           std::to_integer<std::uint32_t>(bytes[offset + 3]);
}

std::string to_hex(std::span<const std::byte> bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const std::byte byte : bytes) {
        const std::uint8_t value = std::to_integer<std::uint8_t>(byte);
        out.push_back(digits[value >> 4]);
        out.push_back(digits[value & 0x0F]);
    }
    return out;
}

std::vector<std::byte> expected_schema2_transform(const std::vector<std::byte>& png,
                                                  std::span<const std::byte> filtered_rows,
                                                  std::uint32_t width,
                                                  std::uint32_t height) {
    struct RawSpan {
        std::size_t raw_offset;
        std::size_t zlib_offset;
        std::size_t length;
    };
    std::vector<std::size_t> idat_file_offsets;
    for (std::size_t offset = 8; offset + 12 <= png.size();) {
        const std::uint32_t length = read_be32(png, offset);
        REQUIRE(length <= png.size() - offset - 12);
        if (png[offset + 4] == std::byte{'I'} && png[offset + 5] == std::byte{'D'} &&
            png[offset + 6] == std::byte{'A'} && png[offset + 7] == std::byte{'T'}) {
            for (std::size_t i = 0; i < length; ++i) {
                idat_file_offsets.push_back(offset + 8 + i);
            }
        }
        offset += static_cast<std::size_t>(length) + 12;
    }

    std::vector<std::byte> zlib;
    zlib.reserve(idat_file_offsets.size());
    for (const std::size_t offset : idat_file_offsets) {
        zlib.push_back(png[offset]);
    }
    REQUIRE(zlib.size() >= 6);

    std::vector<RawSpan> spans;
    std::size_t cursor = 2;
    std::size_t raw_offset = 0;
    bool final = false;
    while (!final) {
        REQUIRE(cursor + 5 <= zlib.size());
        const std::uint8_t bits = std::to_integer<std::uint8_t>(zlib[cursor]);
        final = (bits & 1u) != 0;
        REQUIRE_EQ((bits >> 1) & 3u, 0u);
        const std::size_t length =
            std::to_integer<std::uint8_t>(zlib[cursor + 1]) |
            (static_cast<std::size_t>(std::to_integer<std::uint8_t>(zlib[cursor + 2])) << 8);
        REQUIRE_EQ(static_cast<std::uint16_t>(
                       length ^ (std::to_integer<std::uint8_t>(zlib[cursor + 3]) |
                                 (static_cast<std::uint16_t>(
                                      std::to_integer<std::uint8_t>(zlib[cursor + 4])) << 8))),
                   std::uint16_t{0xFFFF});
        spans.push_back({raw_offset, cursor + 5, length});
        raw_offset += length;
        cursor += 5 + length;
    }
    REQUIRE_EQ(cursor + 4, zlib.size());
    REQUIRE_EQ(raw_offset, filtered_rows.size());

    auto file_offset_for_raw = [&](std::size_t target) {
        for (const RawSpan& span : spans) {
            if (target >= span.raw_offset && target - span.raw_offset < span.length) {
                return idat_file_offsets[span.zlib_offset + target - span.raw_offset];
            }
        }
        REQUIRE(false);
        return std::size_t{0};
    };

    std::vector<std::byte> expected = png;
    const std::size_t row_bytes = static_cast<std::size_t>(width) * 6;
    const std::size_t bpp = 6;
    std::vector<std::byte> previous(row_bytes, std::byte{0});
    std::size_t row_offset = 0;
    for (std::uint32_t row = 0; row < height; ++row) {
        const std::uint8_t filter =
            std::to_integer<std::uint8_t>(filtered_rows[row_offset]);
        std::vector<std::byte> unfiltered(row_bytes);
        for (std::size_t i = 0; i < row_bytes; ++i) {
            const std::uint8_t value =
                std::to_integer<std::uint8_t>(filtered_rows[row_offset + 1 + i]);
            const std::uint8_t left =
                i >= bpp ? std::to_integer<std::uint8_t>(unfiltered[i - bpp]) : 0;
            const std::uint8_t up = std::to_integer<std::uint8_t>(previous[i]);
            const std::uint8_t upper_left =
                i >= bpp ? std::to_integer<std::uint8_t>(previous[i - bpp]) : 0;
            std::uint8_t predictor = 0;
            switch (filter) {
                case 1:
                    predictor = left;
                    break;
                case 2:
                    predictor = up;
                    break;
                case 3:
                    predictor = static_cast<std::uint8_t>(
                        (static_cast<unsigned>(left) + up) / 2);
                    break;
                case 4:
                    predictor = paeth(left, up, upper_left);
                    break;
                default:
                    break;
            }
            unfiltered[i] =
                static_cast<std::byte>(static_cast<std::uint8_t>(value + predictor));
        }

        const std::size_t half = row_bytes / 2;
        const std::size_t raw_row_offset = row_offset;
        expected[file_offset_for_raw(raw_row_offset)] =
            static_cast<std::byte>(filter);
        for (std::size_t i = 0; i < half; ++i) {
            expected[file_offset_for_raw(raw_row_offset + 1 + i)] = unfiltered[2 * i];
            expected[file_offset_for_raw(raw_row_offset + 1 + half + i)] =
                unfiltered[2 * i + 1];
        }
        previous = std::move(unfiltered);
        row_offset += row_bytes + 1;
    }
    REQUIRE_EQ(row_offset, filtered_rows.size());
    return expected;
}

std::vector<std::byte> make_profitable_rgb16_png() {
    return make_png({2, 16}, false, false, false, 256, 128, 1024 * 1024);
}

std::vector<std::byte> make_many_range_rgb16_png() {
    constexpr std::uint32_t width = 1;
    constexpr std::uint32_t height = 100000;
    std::vector<std::byte> png{
        std::byte{0x89}, std::byte{'P'}, std::byte{'N'}, std::byte{'G'},
        std::byte{0x0D}, std::byte{0x0A}, std::byte{0x1A}, std::byte{0x0A}};
    std::vector<std::byte> ihdr;
    append_be32(ihdr, width);
    append_be32(ihdr, height);
    ihdr.insert(ihdr.end(), {std::byte{16}, std::byte{2}, std::byte{0}, std::byte{0},
                             std::byte{0}});
    append_chunk(png, "IHDR", ihdr);
    const std::vector<std::byte> raw = make_scanlines({2, 16}, width, height, false);
    const std::vector<std::byte> zlib = stored_zlib(raw, 2);
    append_chunk(png, "IDAT", zlib);
    append_chunk(png, "IEND", {});
    return png;
}

std::vector<std::byte> make_large_png_for_target_test() {
    constexpr std::uint32_t width = 1024;
    constexpr std::uint32_t height = 700;
    std::vector<std::byte> png{
        std::byte{0x89}, std::byte{'P'}, std::byte{'N'}, std::byte{'G'},
        std::byte{0x0D}, std::byte{0x0A}, std::byte{0x1A}, std::byte{0x0A}};
    std::vector<std::byte> ihdr;
    append_be32(ihdr, width);
    append_be32(ihdr, height);
    ihdr.insert(ihdr.end(), {std::byte{8}, std::byte{0}, std::byte{0}, std::byte{0},
                             std::byte{0}});
    append_chunk(png, "IHDR", ihdr);
    const std::vector<std::byte> raw = make_scanlines({0, 8}, width, height, false);
    const std::vector<std::byte> zlib = stored_zlib(raw, 65535);
    append_chunk(png, "IDAT", zlib);
    append_chunk(png, "IEND", {});
    return png;
}

std::vector<std::byte> make_png_with_excessive_row_count(std::uint32_t height) {
    std::vector<std::byte> png{
        std::byte{0x89}, std::byte{'P'}, std::byte{'N'}, std::byte{'G'},
        std::byte{0x0D}, std::byte{0x0A}, std::byte{0x1A}, std::byte{0x0A}};
    std::vector<std::byte> ihdr;
    append_be32(ihdr, 1);
    append_be32(ihdr, height);
    ihdr.insert(ihdr.end(), {std::byte{8}, std::byte{0}, std::byte{0}, std::byte{0},
                             std::byte{0}});
    append_chunk(png, "IHDR", ihdr);

    std::vector<std::byte> raw;
    raw.reserve(static_cast<std::size_t>(height) * 2);
    for (std::uint32_t row = 0; row < height; ++row) {
        raw.push_back(std::byte{0});  // filter type
        raw.push_back(std::byte{0});  // one grayscale pixel
    }
    const std::vector<std::byte> zlib = stored_zlib(raw, 65535);
    append_chunk(png, "IDAT", zlib);
    append_chunk(png, "IEND", {});
    return png;
}

std::filesystem::path write_temp(std::span<const std::byte> data) {
    static std::atomic_uint32_t serial{0};
    const auto path = std::filesystem::temp_directory_path() /
                      ("digamma-media-png-" + std::to_string(serial++) + ".png");
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    REQUIRE(static_cast<bool>(out));
    out.write(reinterpret_cast<const char*>(data.data()),
              static_cast<std::streamsize>(data.size()));
    REQUIRE(static_cast<bool>(out));
    return path;
}

void verify_png(std::vector<std::byte> png) {
    const auto path = write_temp(png);
    PngPlan plan;
    REQUIRE_EQ(plan_png_file(path, png.size(), plan), Status::kOk);
    REQUIRE(plan.transformable);
    REQUIRE(!plan.segments.empty());
    std::uint64_t next = 0;
    for (const PngSegment& segment : plan.segments) {
        REQUIRE_EQ(segment.file_offset, next);
        REQUIRE(segment.source_length > 0);
        REQUIRE(segment.source_length <= 256ULL * 1024 * 1024);
        next += segment.source_length;
    }
    REQUIRE_EQ(next, png.size());

    Config config;
    std::vector<std::vector<std::byte>> payloads(plan.segments.size());
    for (std::size_t reverse = plan.segments.size(); reverse != 0; --reverse) {
        const std::size_t index = reverse - 1;
        const PngSegment& segment = plan.segments[index];
        const auto source = std::span<const std::byte>(png).subspan(
            static_cast<std::size_t>(segment.file_offset),
            static_cast<std::size_t>(segment.source_length));
        std::vector<std::byte> transformed;
        REQUIRE_EQ(transform_png_segment(source, segment.context, transformed), Status::kOk);
        std::vector<std::byte> restored;
        REQUIRE_EQ(restore_png_segment(transformed, segment.context, restored), Status::kOk);
        REQUIRE(std::equal(restored.begin(), restored.end(), source.begin(), source.end()));

        const Result encoded = compress_png_segment(source, segment.context, config);
        REQUIRE_EQ(encoded.status, Status::kOk);
        PayloadLayoutV2 layout;
        REQUIRE_EQ(parse_layout_v2(encoded.bytes, 16u << 20, layout), Status::kOk);
        REQUIRE_EQ(layout.entries.size(), std::size_t{1});
        REQUIRE(layout.entries[0].recipe_id == kRecipeDglz2 ||
                layout.entries[0].recipe_id == kRecipePngStoredDeflate);
        if (layout.entries[0].recipe_id == kRecipePngStoredDeflate) {
            const Result ordinary = compress_v2_recipe0(source, config);
            REQUIRE_EQ(ordinary.status, Status::kOk);
            REQUIRE(encoded.bytes.size() < ordinary.bytes.size());
        }
        payloads[index] = encoded.bytes;
    }
    std::vector<std::future<Result>> workers(plan.segments.size());
    for (std::size_t reverse = plan.segments.size(); reverse != 0; --reverse) {
        const std::size_t index = reverse - 1;
        const std::uint32_t expected =
            static_cast<std::uint32_t>(plan.segments[index].source_length);
        workers[index] = std::async(std::launch::async, [&, index, expected] {
            return decompress(payloads[index], expected, params_of(Config{}), 16u << 20);
        });
    }
    for (std::size_t reverse = plan.segments.size(); reverse != 0; --reverse) {
        const std::size_t index = reverse - 1;
        const Result decoded = workers[index].get();
        REQUIRE_EQ(decoded.status, Status::kOk);
        const PngSegment& segment = plan.segments[index];
        const auto source = std::span<const std::byte>(png).subspan(
            static_cast<std::size_t>(segment.file_offset),
            static_cast<std::size_t>(segment.source_length));
        REQUIRE(std::equal(decoded.bytes.begin(), decoded.bytes.end(), source.begin(), source.end()));
    }
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

}  // namespace

TEST(png_stored_deflate_all_legal_color_depth_families_filters_and_adam7) {
    constexpr std::array<ImageFormat, 15> formats{{
        {0, 1}, {0, 2}, {0, 4}, {0, 8}, {0, 16},
        {2, 8}, {2, 16}, {3, 1}, {3, 2}, {3, 4}, {3, 8},
        {4, 8}, {4, 16}, {6, 8}, {6, 16},
    }};
    for (const ImageFormat format : formats) {
        verify_png(make_png(format, false));
        verify_png(make_png(format, true));
    }
}

TEST(png_rgb16_schema2_forward_inverse_preserves_all_filters_and_pixel_byte_order) {
    constexpr std::uint32_t width = 9;
    constexpr std::uint32_t height = 7;
    const std::vector<std::byte> png = make_png({2, 16}, false);
    const std::vector<std::byte> filtered = make_scanlines({2, 16}, width, height, false);
    std::array<bool, 5> seen_filters{};
    const std::size_t row_bytes = static_cast<std::size_t>(width) * 6;
    for (std::size_t offset = 0; offset < filtered.size(); offset += row_bytes + 1) {
        seen_filters[std::to_integer<std::uint8_t>(filtered[offset])] = true;
    }
    REQUIRE(std::all_of(seen_filters.begin(), seen_filters.end(), [](bool seen) { return seen; }));

    const auto path = write_temp(png);
    PngPlan plan;
    REQUIRE_EQ(plan_png_file(path, png.size(), plan), Status::kOk);
    REQUIRE(plan.transformable);
    REQUIRE_EQ(plan.segments.size(), std::size_t{1});
    const PngSegment& segment = plan.segments.front();
    REQUIRE_EQ(segment.context[4], std::byte{1});
    REQUIRE(!segment.alternate_context.empty());
    REQUIRE_EQ(segment.alternate_context[4], std::byte{2});
    REQUIRE_EQ(segment.alternate_context[5], std::byte{1});

    std::vector<std::byte> transformed;
    REQUIRE_EQ(transform_png_segment(png, segment.alternate_context, transformed), Status::kOk);
    REQUIRE_EQ(transformed,
               expected_schema2_transform(png, filtered, width, height));
    std::vector<std::byte> restored;
    REQUIRE_EQ(restore_png_segment(transformed, segment.alternate_context, restored),
               Status::kOk);
    REQUIRE_EQ(restored, png);

    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

TEST(png_schema1_context_wire_golden_unchanged) {
    const std::vector<std::byte> png =
        make_png({0, 8}, false, false, false, 1, 1, 1024);
    const auto path = write_temp(png);
    PngPlan plan;
    REQUIRE_EQ(plan_png_file(path, png.size(), plan), Status::kOk);
    REQUIRE(plan.transformable);
    REQUIRE_EQ(plan.segments.size(), std::size_t{1});
    constexpr std::string_view kSchema1ContextHex =
        "4d32504e010000000000000000680000000000000001000000010000000800000100000003000000"
        "00000000000001000000000001000000010000000100000000000000000000000000000000000000"
        "004100000000000000ffffffff000000000141000000000000000200000000000000000000000000"
        "00000043000000000000002500000000000000ffffffff00000000";
    REQUIRE_EQ(to_hex(plan.segments[0].context), std::string(kSchema1ContextHex));
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

TEST(png_schema2_context_budget_drops_only_schema2_candidates) {
    constexpr std::uint64_t kContextBudget = 32ULL * 1024 * 1024;
    const std::vector<std::byte> png = make_many_range_rgb16_png();
    const auto path = write_temp(png);
    PngPlan plan;
    REQUIRE_EQ(plan_png_file(path, png.size(), plan, 512ULL * 1024), Status::kOk);
    REQUIRE(plan.transformable);
    REQUIRE(plan.segments.size() > 1);

    std::uint64_t schema1_capacity = 0;
    std::uint64_t total_capacity = 0;
    for (const PngSegment& segment : plan.segments) {
        REQUIRE(!segment.context.empty());
        REQUIRE_EQ(validate_png_segment_context(segment.context), Status::kOk);
        REQUIRE(segment.alternate_context.empty());
        schema1_capacity += segment.context.capacity();
        total_capacity += segment.context.capacity() + segment.alternate_context.capacity();
    }
    REQUIRE(schema1_capacity < kContextBudget);
    REQUIRE(schema1_capacity * 2 > kContextBudget);
    REQUIRE(total_capacity <= kContextBudget);

    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

TEST(png_schema2_context_rejects_unknown_schema_layout_and_invalid_geometry_safely) {
    const std::vector<std::byte> png = make_png({2, 16}, false);
    const auto path = write_temp(png);
    PngPlan plan;
    REQUIRE_EQ(plan_png_file(path, png.size(), plan), Status::kOk);
    REQUIRE(plan.transformable);
    REQUIRE(!plan.segments[0].alternate_context.empty());
    const std::vector<std::byte>& context = plan.segments[0].alternate_context;
    const auto reader_status = [&](std::span<const std::byte> recipe_header) {
        const StreamInput stream{png.size(), png};
        const EntryInputV2 entry{png.size(), kRecipePngStoredDeflate, kStreamStored,
                                 recipe_header, {&stream, 1}};
        std::vector<std::byte> payload;
        REQUIRE_EQ(serialize_payload_v2({&entry, 1}, payload), Status::kOk);
        return decompress(payload, static_cast<std::uint32_t>(png.size()),
                          params_of(Config{})).status;
    };

    std::vector<std::byte> bad = context;
    bad[4] = std::byte{3};
    REQUIRE_EQ(validate_png_segment_context(bad), Status::kUnsupported);
    REQUIRE_EQ(reader_status(bad), Status::kUnsupported);
    bad = context;
    bad[5] = std::byte{2};
    REQUIRE_EQ(validate_png_segment_context(bad), Status::kUnsupported);
    REQUIRE_EQ(reader_status(bad), Status::kUnsupported);

    for (const auto [field_offset, replacement] :
         {std::pair<std::size_t, std::byte>{30, std::byte{8}},
          {31, std::byte{6}}, {32, std::byte{1}}}) {
        bad = context;
        bad[field_offset] = replacement;
        REQUIRE_EQ(validate_png_segment_context(bad), Status::kInvalid);
        REQUIRE_EQ(reader_status(bad), Status::kInvalid);
    }

    bad = context;
    bad.resize(bad.size() - 1);
    REQUIRE_EQ(validate_png_segment_context(bad), Status::kInvalid);
    REQUIRE_EQ(reader_status(bad), Status::kInvalid);

    bad = context;
    bad[22] = std::byte{0xFF};
    bad[23] = std::byte{0xFF};
    bad[24] = std::byte{0xFF};
    bad[25] = std::byte{0x7F};  // row geometry overflows the bounded row size
    REQUIRE_EQ(validate_png_segment_context(bad), Status::kInvalid);
    REQUIRE_EQ(reader_status(bad), Status::kInvalid);

    bad = context;
    bad[41] = std::byte{1};
    bad[42] = std::byte{0};
    bad[43] = std::byte{0x10};
    bad[44] = std::byte{0};  // checkpoint exceeds the 1 MiB policy limit
    REQUIRE_EQ(validate_png_segment_context(bad), Status::kInvalid);
    REQUIRE_EQ(reader_status(bad), Status::kInvalid);

    // Schema-2's fixed fields end at byte 45; records follow the checkpoint.
    const std::uint32_t row_count =
        std::to_integer<std::uint8_t>(context[33]) |
        (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(context[34])) << 8) |
        (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(context[35])) << 16) |
        (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(context[36])) << 24);
    const std::size_t ops_offset = 45 + row_count * 28;
    REQUIRE(ops_offset < context.size());
    bad = context;
    bad[ops_offset] = std::byte{2};
    REQUIRE_EQ(validate_png_segment_context(bad), Status::kUnsupported);
    REQUIRE_EQ(reader_status(bad), Status::kUnsupported);

    bad = context;
    std::fill_n(bad.begin() + static_cast<std::ptrdiff_t>(ops_offset + 9), 8, std::byte{0});
    REQUIRE_EQ(validate_png_segment_context(bad), Status::kInvalid);
    REQUIRE_EQ(reader_status(bad), Status::kInvalid);

    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

TEST(png_rgb16_writer_selects_smallest_full_payload_and_keeps_recipe0_fallback) {
    const std::vector<std::byte> small_png = make_png({2, 16}, false);
    const auto small_path = write_temp(small_png);
    PngPlan small_plan;
    REQUIRE_EQ(plan_png_file(small_path, small_png.size(), small_plan), Status::kOk);
    REQUIRE(small_plan.transformable);
    REQUIRE(!small_plan.segments[0].alternate_context.empty());
    const Result small_recipe0 = compress_v2_recipe0(small_png);
    const Result small_selected = compress_png_segment_candidates(
        small_png, small_plan.segments[0].context,
        small_plan.segments[0].alternate_context);
    REQUIRE_EQ(small_recipe0.status, Status::kOk);
    REQUIRE_EQ(small_selected.status, Status::kOk);
    PayloadLayoutV2 small_layout;
    REQUIRE_EQ(parse_layout_v2(small_selected.bytes, 16u << 20, small_layout), Status::kOk);
    REQUIRE_EQ(small_layout.entries[0].recipe_id, kRecipeDglz2);
    REQUIRE_EQ(small_selected.bytes, small_recipe0.bytes);

    const std::vector<std::byte> large_png = make_profitable_rgb16_png();
    const auto large_path = write_temp(large_png);
    PngPlan large_plan;
    REQUIRE_EQ(plan_png_file(large_path, large_png.size(), large_plan), Status::kOk);
    REQUIRE(large_plan.transformable);
    REQUIRE_EQ(large_plan.segments.size(), std::size_t{1});
    const auto& segment = large_plan.segments[0];
    const Result schema1_min = compress_png_segment(large_png, segment.context);
    const Result schema2_min =
        compress_png_segment(large_png, segment.alternate_context);
    const Result selected = compress_png_segment_candidates(
        large_png, segment.context, segment.alternate_context);
    const Result large_recipe0 = compress_v2_recipe0(large_png);
    REQUIRE_EQ(schema1_min.status, Status::kOk);
    REQUIRE_EQ(schema2_min.status, Status::kOk);
    REQUIRE_EQ(large_recipe0.status, Status::kOk);
    REQUIRE_EQ(selected.status, Status::kOk);
    REQUIRE_EQ(selected.bytes.size(),
               std::min({schema1_min.bytes.size(), schema2_min.bytes.size(),
                           large_recipe0.bytes.size()}));
    REQUIRE(selected.bytes.size() < large_png.size());
    PayloadLayoutV2 selected_layout;
    REQUIRE_EQ(parse_layout_v2(selected.bytes, 16u << 20, selected_layout), Status::kOk);
    if (selected_layout.entries[0].recipe_id == kRecipePngStoredDeflate) {
        REQUIRE(selected_layout.entries[0].recipe_header[4] == std::byte{1} ||
                selected_layout.entries[0].recipe_header[4] == std::byte{2});
    } else {
        REQUIRE_EQ(selected_layout.entries[0].recipe_id, kRecipeDglz2);
    }

    std::error_code ignored;
    std::filesystem::remove(small_path, ignored);
    std::filesystem::remove(large_path, ignored);
}

TEST(media_max_staged_selection_final_encodes_only_the_fast_winner_with_shallow_max_chain) {
    const std::vector<std::byte> source = make_profitable_rgb16_png();
    const auto path = write_temp(source);
    PngPlan plan;
    REQUIRE_EQ(plan_png_file(path, source.size(), plan), Status::kOk);
    REQUIRE(plan.transformable);
    REQUIRE_EQ(plan.segments.size(), std::size_t{1});

    Config fast_config;
    Config max_config;
    max_config.inner.max = true;
    const PngSegment& segment = plan.segments[0];
    const Result selected_fast = compress_png_segment_candidates(
        source, segment.context, segment.alternate_context, fast_config);
    const Result staged = compress_png_segment_candidates_staged_max(
        source, segment.context, segment.alternate_context, max_config);
    REQUIRE_EQ(selected_fast.status, Status::kOk);
    REQUIRE_EQ(staged.status, Status::kOk);

    PayloadLayoutV2 fast_layout;
    PayloadLayoutV2 staged_layout;
    REQUIRE_EQ(parse_layout_v2(selected_fast.bytes, 16u << 20, fast_layout), Status::kOk);
    REQUIRE_EQ(parse_layout_v2(staged.bytes, 16u << 20, staged_layout), Status::kOk);
    REQUIRE_EQ(staged_layout.entries.size(), std::size_t{1});
    const EntryRecordV2& fast_entry = fast_layout.entries[0];
    const EntryRecordV2& staged_entry = staged_layout.entries[0];
    REQUIRE_EQ(staged_entry.recipe_id, fast_entry.recipe_id);
    REQUIRE_EQ(staged_entry.recipe_header, fast_entry.recipe_header);

    std::span<const std::byte> chosen_context;
    std::vector<std::byte> transformed;
    if (fast_entry.recipe_id == kRecipePngStoredDeflate) {
        chosen_context = fast_entry.recipe_header;
        REQUIRE_EQ(transform_png_segment(source, chosen_context, transformed), Status::kOk);
    } else {
        REQUIRE_EQ(fast_entry.recipe_id, kRecipeDglz2);
        transformed = source;
    }

    const dglz2::MatchFinderParams staged_match_finder{64, 96, 2};
    const dglz2::Result inner = dglz2::detail::compress_with_match_finder(
        transformed, max_config.inner, staged_match_finder);
    REQUIRE_EQ(inner.status, Status::kOk);
    const bool stored = max_config.store_fallback && inner.bytes.size() >= transformed.size();
    const std::span<const std::byte> stream_bytes =
        stored ? std::span<const std::byte>(transformed)
               : std::span<const std::byte>(inner.bytes);
    const StreamInput stream{transformed.size(), stream_bytes};
    const EntryInputV2 expected_entry{
        source.size(), fast_entry.recipe_id,
        static_cast<std::uint8_t>(stored ? kStreamStored : 0), chosen_context, {&stream, 1}};
    std::vector<std::byte> expected_payload;
    REQUIRE_EQ(serialize_payload_v2({&expected_entry, 1}, expected_payload), Status::kOk);
    REQUIRE_EQ(staged.bytes, expected_payload);

    Params max_params = params_of(max_config);
    const Result decoded = decompress(staged.bytes, static_cast<std::uint32_t>(source.size()),
                                      max_params, 16u << 20);
    REQUIRE_EQ(decoded.status, Status::kOk);
    REQUIRE_EQ(decoded.bytes, source);

    Config invalid_fast_config;
    REQUIRE_EQ(compress_png_segment_candidates_staged_max(
                   source, segment.context, segment.alternate_context, invalid_fast_config)
                   .status,
               Status::kInvalid);

    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

TEST(png_invalid_apng_crc_and_unsupported_deflate_select_fallback) {
    for (const std::vector<std::byte>& png :
         {make_png({2, 8}, false, true), make_png({2, 8}, false, false, true)}) {
        const auto path = write_temp(png);
        PngPlan plan;
        REQUIRE_EQ(plan_png_file(path, png.size(), plan), Status::kOk);
        REQUIRE(!plan.transformable);
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }

    std::vector<std::byte> unsupported = make_png({0, 8}, false);
    // Locate the first IDAT body and replace its stored block BTYPE with fixed
    // Huffman. The scanner must choose recipe 0 without interpreting the rest.
    for (std::size_t i = 8; i + 12 < unsupported.size();) {
        const std::uint32_t length =
            (std::to_integer<std::uint32_t>(unsupported[i]) << 24) |
            (std::to_integer<std::uint32_t>(unsupported[i + 1]) << 16) |
            (std::to_integer<std::uint32_t>(unsupported[i + 2]) << 8) |
            std::to_integer<std::uint32_t>(unsupported[i + 3]);
        if (unsupported[i + 4] == std::byte{'I'} && unsupported[i + 5] == std::byte{'D'}) {
            unsupported[i + 8 + 2] = std::byte{0x02};  // BTYPE=1
            const std::uint32_t crc = crc32(
                std::span<const std::byte>(unsupported).subspan(i + 4, length + 4));
            const std::size_t crc_offset = i + 8 + length;
            unsupported[crc_offset] = static_cast<std::byte>((crc >> 24) & 0xFFu);
            unsupported[crc_offset + 1] = static_cast<std::byte>((crc >> 16) & 0xFFu);
            unsupported[crc_offset + 2] = static_cast<std::byte>((crc >> 8) & 0xFFu);
            unsupported[crc_offset + 3] = static_cast<std::byte>(crc & 0xFFu);
            break;
        }
        i += static_cast<std::size_t>(length) + 12;
    }
    const auto path = write_temp(unsupported);
    PngPlan plan;
    REQUIRE_EQ(plan_png_file(path, unsupported.size(), plan), Status::kOk);
    REQUIRE(!plan.transformable);
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

TEST(media_v2_recipe0_fallback_roundtrip_and_bounds) {
    const std::array<std::byte, 5> raw{std::byte{'h'}, std::byte{'e'}, std::byte{'l'},
                                       std::byte{'l'}, std::byte{'o'}};
    const StreamInput stream{raw.size(), raw};
    const EntryInputV2 entry{raw.size(), kRecipeDglz2, kStreamStored, {}, {&stream, 1}};
    std::vector<std::byte> payload;
    REQUIRE_EQ(serialize_payload_v2({&entry, 1}, payload), Status::kOk);
    REQUIRE_EQ(payload[0], static_cast<std::byte>(kPayloadVersion2));
    const Result decoded =
        decompress(payload, static_cast<std::uint32_t>(raw.size()), params_of(Config{}));
    REQUIRE_EQ(decoded.status, Status::kOk);
    REQUIRE(std::equal(decoded.bytes.begin(), decoded.bytes.end(), raw.begin(), raw.end()));

    PayloadLayoutV2 layout;
    REQUIRE_EQ(parse_layout_v2(payload, 1024, layout), Status::kOk);
    std::vector<std::byte> bad = payload;
    bad[0] = std::byte{3};
    REQUIRE_EQ(parse_layout_v2(bad, 1024, layout), Status::kUnsupported);
    bad = payload;
    bad.push_back(std::byte{0});
    REQUIRE_EQ(parse_layout_v2(bad, 1024, layout), Status::kCorrupt);
}

TEST(png_recipe_selection_is_independent_of_store_fallback) {
    const std::vector<std::byte> png = make_png({2, 8}, false);
    const auto path = write_temp(png);
    PngPlan plan;
    REQUIRE_EQ(plan_png_file(path, png.size(), plan), Status::kOk);
    REQUIRE(plan.transformable);
    REQUIRE_EQ(plan.segments.size(), std::size_t{1});

    Config config;
    config.store_fallback = false;
    const Result encoded = compress_png_segment(png, plan.segments[0].context, config);
    REQUIRE_EQ(encoded.status, Status::kOk);
    PayloadLayoutV2 layout;
    REQUIRE_EQ(parse_layout_v2(encoded.bytes, 16u << 20, layout), Status::kOk);
    REQUIRE_EQ(layout.entries.size(), std::size_t{1});
    REQUIRE_EQ(layout.entries[0].recipe_id, kRecipeDglz2);
    REQUIRE_EQ(layout.entries[0].stream_flags, std::uint8_t{0});

    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

TEST(png_excessive_scanline_count_falls_back_before_unbounded_growth) {
    const std::vector<std::byte> png =
        make_png_with_excessive_row_count(kMaxPngPlanOps + 1);
    const auto path = write_temp(png);
    PngPlan plan;
    REQUIRE_EQ(plan_png_file(path, png.size(), plan), Status::kOk);
    REQUIRE(!plan.transformable);
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

TEST(png_planner_cancellation_returns_no_partial_plan) {
    const std::vector<std::byte> png = make_png({2, 8}, false);
    const auto path = write_temp(png);
    std::atomic_bool cancel{true};
    PngPlan plan;
    plan.transformable = true;
    REQUIRE_EQ(plan_png_file(path, png.size(), plan, 256ULL * 1024 * 1024, &cancel),
               Status::kInvalid);
    REQUIRE(!plan.transformable);
    REQUIRE(plan.segments.empty());
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

TEST(png_plan_respects_requested_block_target) {
    const std::vector<std::byte> png = make_large_png_for_target_test();
    const auto path = write_temp(png);
    for (const std::uint64_t target : {256ULL * 1024, 512ULL * 1024}) {
        PngPlan plan;
        REQUIRE_EQ(plan_png_file(path, png.size(), plan, target), Status::kOk);
        REQUIRE(plan.transformable);
        REQUIRE_EQ(plan.segments.size(), target == 256ULL * 1024 ? std::size_t{3}
                                                                 : std::size_t{2});
        std::uint64_t next = 0;
        for (const PngSegment& segment : plan.segments) {
            REQUIRE_EQ(segment.file_offset, next);
            REQUIRE(segment.source_length > 0);
            REQUIRE(segment.source_length <= target);
            next += segment.source_length;
        }
        REQUIRE_EQ(next, png.size());
    }
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}
