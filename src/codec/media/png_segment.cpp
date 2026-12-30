#include "png_segment.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <new>
#include <utility>

#include "payload.hpp"

namespace digamma::codec::media::detail {
namespace {

constexpr std::array<std::byte, 8> kPngSignature{
    std::byte{0x89}, std::byte{'P'}, std::byte{'N'}, std::byte{'G'},
    std::byte{0x0D}, std::byte{0x0A}, std::byte{0x1A}, std::byte{0x0A}};
constexpr std::uint64_t kMaxPngPlanBytes = 32ULL * 1024 * 1024;
constexpr std::uint64_t kMaxPngSegmentSize = 256ULL * 1024 * 1024;
constexpr std::uint64_t kMaxPngFileSize = 512ULL * 1024 * 1024;
constexpr std::size_t kIoBufferSize = 64 * 1024;

[[nodiscard]] bool is_cancelled(const std::atomic_bool* cancel) noexcept {
    return cancel != nullptr && cancel->load(std::memory_order_relaxed);
}

struct IdatSpan {
    std::uint64_t file_offset = 0;
    std::uint64_t zlib_offset = 0;
    std::uint64_t length = 0;
};

struct RawSpan {
    std::uint64_t raw_offset = 0;
    std::uint64_t zlib_offset = 0;
    std::uint64_t length = 0;
};

struct RowInfo {
    std::uint64_t raw_offset = 0;
    std::uint64_t file_offset = 0;
    std::uint32_t row_bytes = 0;
    std::uint32_t pass_width = 0;
    std::uint32_t pass_height = 0;
    std::uint32_t pass_row = 0;
    std::uint16_t bpp = 0;
    std::uint8_t pass = 0;
    std::uint8_t filter = 0;
};

struct PngInfo {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint8_t depth = 0;
    std::uint8_t color = 0;
    std::uint8_t interlace = 0;
    bool has_plte = false;
    std::uint32_t palette_entries = 0;
    std::vector<IdatSpan> idats;
    std::vector<RawSpan> raw_spans;
    std::vector<RowInfo> rows;
    std::uint64_t zlib_size = 0;
    std::uint64_t raw_size = 0;
};

[[nodiscard]] std::uint32_t be32(const std::byte* p) noexcept {
    return (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[0])) << 24) |
           (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[1])) << 16) |
           (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[2])) << 8) |
           static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[3]));
}

[[nodiscard]] std::uint32_t crc32_update(std::uint32_t crc,
                                        std::span<const std::byte> bytes) noexcept {
    for (const std::byte value : bytes) {
        crc ^= std::to_integer<std::uint8_t>(value);
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1u) != 0 ? 0xEDB88320u : 0u);
        }
    }
    return crc;
}

[[nodiscard]] bool add_u64(std::uint64_t a, std::uint64_t b, std::uint64_t& out) noexcept {
    if (b > std::numeric_limits<std::uint64_t>::max() - a) {
        return false;
    }
    out = a + b;
    return true;
}

[[nodiscard]] std::uint8_t channels_for(std::uint8_t color) noexcept {
    switch (color) {
        case 0:
        case 3:
            return 1;
        case 2:
            return 3;
        case 4:
            return 2;
        case 6:
            return 4;
        default:
            return 0;
    }
}

[[nodiscard]] bool valid_depth(std::uint8_t color, std::uint8_t depth) noexcept {
    switch (color) {
        case 0:
            return depth == 1 || depth == 2 || depth == 4 || depth == 8 || depth == 16;
        case 2:
        case 4:
        case 6:
            return depth == 8 || depth == 16;
        case 3:
            return depth == 1 || depth == 2 || depth == 4 || depth == 8;
        default:
            return false;
    }
}

[[nodiscard]] bool row_bytes_for(std::uint32_t width, std::uint8_t channels,
                                 std::uint8_t depth, std::uint32_t& row_bytes,
                                 std::uint16_t& bpp) noexcept {
    const std::uint64_t bits = static_cast<std::uint64_t>(width) * channels * depth;
    const std::uint64_t bytes = (bits + 7) / 8;
    const std::uint64_t bytes_per_pixel =
        std::max<std::uint64_t>(1, (static_cast<std::uint64_t>(channels) * depth + 7) / 8);
    if (bytes > std::numeric_limits<std::uint32_t>::max() ||
        bytes_per_pixel > std::numeric_limits<std::uint16_t>::max()) {
        return false;
    }
    row_bytes = static_cast<std::uint32_t>(bytes);
    bpp = static_cast<std::uint16_t>(bytes_per_pixel);
    return true;
}

class IdatReader {
public:
    IdatReader(std::ifstream& input, const std::vector<IdatSpan>& spans,
               std::uint64_t total, const std::atomic_bool* cancel) noexcept
        : input_(input), spans_(spans), total_(total), cancel_(cancel) {}

    [[nodiscard]] bool read(std::uint64_t offset, std::span<std::byte> out) {
        if (offset > total_ || out.size() > total_ - offset) {
            return false;
        }
        std::size_t written = 0;
        while (written < out.size()) {
            if (is_cancelled(cancel_)) {
                return false;
            }
            const std::uint64_t at = offset + written;
            auto it = std::upper_bound(
                spans_.begin(), spans_.end(), at,
                [](std::uint64_t value, const IdatSpan& span) {
                    return value < span.zlib_offset;
                });
            if (it == spans_.begin()) {
                return false;
            }
            --it;
            if (at < it->zlib_offset || at - it->zlib_offset >= it->length) {
                return false;
            }
            const std::uint64_t within = at - it->zlib_offset;
            const std::size_t count = static_cast<std::size_t>(
                std::min<std::uint64_t>(it->length - within, out.size() - written));
            input_.clear();
            input_.seekg(static_cast<std::streamoff>(it->file_offset + within), std::ios::beg);
            if (!input_) {
                return false;
            }
            input_.read(reinterpret_cast<char*>(out.data() + written),
                        static_cast<std::streamsize>(count));
            if (input_.gcount() != static_cast<std::streamsize>(count)) {
                return false;
            }
            written += count;
        }
        return true;
    }

private:
    std::ifstream& input_;
    const std::vector<IdatSpan>& spans_;
    std::uint64_t total_;
    const std::atomic_bool* cancel_;
};

[[nodiscard]] bool scan_chunks(std::ifstream& input, std::uint64_t file_size, PngInfo& png,
                               const std::atomic_bool* cancel) {
    input.clear();
    input.seekg(0, std::ios::beg);
    std::array<std::byte, 8> signature{};
    input.read(reinterpret_cast<char*>(signature.data()), signature.size());
    if (input.gcount() != static_cast<std::streamsize>(signature.size()) ||
        signature != kPngSignature) {
        return false;
    }

    std::uint64_t offset = 8;
    bool have_ihdr = false;
    bool have_idat = false;
    bool idat_ended = false;
    bool have_iend = false;
    bool have_plte = false;
    std::uint64_t zlib_offset = 0;
    std::array<std::byte, kIoBufferSize> buffer{};

    while (offset < file_size) {
        if (is_cancelled(cancel)) {
            return false;
        }
        if (file_size - offset < 12) {
            return false;
        }
        std::array<std::byte, 8> chunk_head{};
        input.clear();
        input.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
        input.read(reinterpret_cast<char*>(chunk_head.data()), chunk_head.size());
        if (input.gcount() != static_cast<std::streamsize>(chunk_head.size())) {
            return false;
        }
        const std::uint32_t length = be32(chunk_head.data());
        const std::array<std::byte, 4> type{chunk_head[4], chunk_head[5],
                                            chunk_head[6], chunk_head[7]};
        for (const std::byte c : type) {
            const std::uint8_t v = std::to_integer<std::uint8_t>(c);
            if (!((v >= 'A' && v <= 'Z') || (v >= 'a' && v <= 'z'))) {
                return false;
            }
        }
        if ((std::to_integer<std::uint8_t>(type[2]) & 0x20u) != 0) {
            return false;  // PNG reserves the third type letter as uppercase.
        }
        const std::uint64_t data_offset = offset + 8;
        if (length > file_size - data_offset - 4) {
            return false;
        }
        const std::uint64_t next_offset = data_offset + length + 4;

        std::uint32_t crc = crc32_update(0xFFFFFFFFu, type);
        input.clear();
        input.seekg(static_cast<std::streamoff>(data_offset), std::ios::beg);
        std::uint64_t left = length;
        std::vector<std::byte> ihdr;
        if (type == std::array<std::byte, 4>{std::byte{'I'}, std::byte{'H'},
                                             std::byte{'D'}, std::byte{'R'}}) {
            if (offset != 8 || have_ihdr || length != 13) {
                return false;
            }
            ihdr.resize(13);
            input.read(reinterpret_cast<char*>(ihdr.data()), 13);
            if (input.gcount() != 13) {
                return false;
            }
            crc = crc32_update(crc, ihdr);
            left = 0;
            png.width = be32(ihdr.data());
            png.height = be32(ihdr.data() + 4);
            png.depth = std::to_integer<std::uint8_t>(ihdr[8]);
            png.color = std::to_integer<std::uint8_t>(ihdr[9]);
            png.interlace = std::to_integer<std::uint8_t>(ihdr[12]);
            if (png.width == 0 || png.height == 0 ||
                !valid_depth(png.color, png.depth) ||
                std::to_integer<std::uint8_t>(ihdr[10]) != 0 ||
                std::to_integer<std::uint8_t>(ihdr[11]) != 0 ||
                png.interlace > 1) {
                return false;
            }
            have_ihdr = true;
        } else if (type == std::array<std::byte, 4>{std::byte{'I'}, std::byte{'D'},
                                                    std::byte{'A'}, std::byte{'T'}}) {
            if (!have_ihdr || idat_ended) {
                return false;
            }
            have_idat = true;
            std::uint64_t next_zlib = 0;
            if (!add_u64(zlib_offset, length, next_zlib)) {
                return false;
            }
            if (length != 0) {
                png.idats.push_back({data_offset, zlib_offset, length});
                if (png.idats.size() > kMaxPngPlanOps) {
                    return false;
                }
            }
            zlib_offset = next_zlib;
            // CRC still covers the full chunk data.
            while (left != 0) {
                if (is_cancelled(cancel)) {
                    return false;
                }
                const std::size_t count =
                    static_cast<std::size_t>(std::min<std::uint64_t>(left, buffer.size()));
                input.read(reinterpret_cast<char*>(buffer.data()),
                           static_cast<std::streamsize>(count));
                if (input.gcount() != static_cast<std::streamsize>(count)) {
                    return false;
                }
                crc = crc32_update(crc, std::span<const std::byte>(buffer).first(count));
                left -= count;
            }
        } else {
            if (have_idat) {
                idat_ended = true;
            }
            if (!have_ihdr || (std::to_integer<std::uint8_t>(type[0]) & 0x20u) == 0) {
                const bool known_critical =
                    type == std::array<std::byte, 4>{std::byte{'P'}, std::byte{'L'},
                                                     std::byte{'T'}, std::byte{'E'}} ||
                    type == std::array<std::byte, 4>{std::byte{'I'}, std::byte{'E'},
                                                     std::byte{'N'}, std::byte{'D'}};
                if (!known_critical) {
                    return false;
                }
            }
            if (type == std::array<std::byte, 4>{std::byte{'a'}, std::byte{'c'},
                                                 std::byte{'T'}, std::byte{'L'}} ||
                type == std::array<std::byte, 4>{std::byte{'f'}, std::byte{'c'},
                                                 std::byte{'T'}, std::byte{'L'}} ||
                type == std::array<std::byte, 4>{std::byte{'f'}, std::byte{'d'},
                                                 std::byte{'A'}, std::byte{'T'}}) {
                return false;  // APNG is preserved through recipe 0.
            }
            if (type == std::array<std::byte, 4>{std::byte{'P'}, std::byte{'L'},
                                                 std::byte{'T'}, std::byte{'E'}}) {
                if (have_plte || have_idat || length == 0 || length > 768 ||
                    (length % 3) != 0 || png.color == 0 || png.color == 4) {
                    return false;
                }
                have_plte = true;
                png.has_plte = true;
                png.palette_entries = length / 3;
            }
            if (type == std::array<std::byte, 4>{std::byte{'I'}, std::byte{'E'},
                                                 std::byte{'N'}, std::byte{'D'}}) {
                if (length != 0 || !have_idat) {
                    return false;
                }
                have_iend = true;
            }
            while (left != 0) {
                if (is_cancelled(cancel)) {
                    return false;
                }
                const std::size_t count =
                    static_cast<std::size_t>(std::min<std::uint64_t>(left, buffer.size()));
                input.read(reinterpret_cast<char*>(buffer.data()),
                           static_cast<std::streamsize>(count));
                if (input.gcount() != static_cast<std::streamsize>(count)) {
                    return false;
                }
                crc = crc32_update(crc, std::span<const std::byte>(buffer).first(count));
                left -= count;
            }
        }

        std::array<std::byte, 4> crc_bytes{};
        input.read(reinterpret_cast<char*>(crc_bytes.data()), 4);
        if (input.gcount() != 4 || ~crc != be32(crc_bytes.data())) {
            return false;
        }
        offset = next_offset;
        if (have_iend) {
            return offset == file_size;
        }
    }
    return false;
}

[[nodiscard]] bool zlib_raw_spans(std::ifstream& input, PngInfo& png,
                                 const std::atomic_bool* cancel) {
    if (png.zlib_size < 6) {
        return false;
    }
    IdatReader reader(input, png.idats, png.zlib_size, cancel);
    std::array<std::byte, 2> zhead{};
    if (!reader.read(0, zhead)) {
        return false;
    }
    const std::uint8_t cmf = std::to_integer<std::uint8_t>(zhead[0]);
    const std::uint8_t flg = std::to_integer<std::uint8_t>(zhead[1]);
    if ((cmf & 0x0Fu) != 8 || (cmf >> 4) > 7 ||
        ((static_cast<unsigned>(cmf) << 8) | flg) % 31 != 0 ||
        (flg & 0x20u) != 0) {
        return false;
    }

    std::uint64_t cursor = 2;
    std::uint64_t raw_offset = 0;
    bool final_block = false;
    for (std::uint64_t blocks = 0; !final_block; ++blocks) {
        if (is_cancelled(cancel)) {
            return false;
        }
        if (blocks >= (1u << 20) || cursor > png.zlib_size - 5) {
            return false;
        }
        std::array<std::byte, 5> head{};
        if (!reader.read(cursor, head)) {
            return false;
        }
        const std::uint8_t bits = std::to_integer<std::uint8_t>(head[0]);
        final_block = (bits & 1u) != 0;
        const std::uint8_t type = static_cast<std::uint8_t>((bits >> 1) & 3u);
            if (type != 0) {
                return false;  // dynamic/fixed Huffman streams use recipe 0.
        }
        const std::uint16_t len = static_cast<std::uint16_t>(
            std::to_integer<std::uint8_t>(head[1]) |
            (static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(head[2])) << 8));
        const std::uint16_t nlen = static_cast<std::uint16_t>(
            std::to_integer<std::uint8_t>(head[3]) |
            (static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(head[4])) << 8));
        if (static_cast<std::uint16_t>(len ^ nlen) != 0xFFFFu) {
            return false;
        }
        cursor += 5;
        if (len != 0) {
            std::uint64_t next_raw = 0;
            std::uint64_t next_zlib = 0;
            if (!add_u64(raw_offset, len, next_raw) ||
                !add_u64(cursor, len, next_zlib) || next_zlib > png.zlib_size) {
                return false;
            }
            png.raw_spans.push_back({raw_offset, cursor, len});
            if (png.raw_spans.size() > kMaxPngPlanOps) {
                return false;
            }
            raw_offset = next_raw;
            cursor = next_zlib;
        }
    }
    if (cursor > png.zlib_size - 4 || cursor + 4 != png.zlib_size) {
        return false;
    }
    png.raw_size = raw_offset;
    return true;
}

[[nodiscard]] bool read_raw(std::ifstream& input, const PngInfo& png, std::uint64_t offset,
                            std::span<std::byte> out, const std::atomic_bool* cancel) {
    if (offset > png.raw_size || out.size() > png.raw_size - offset) {
        return false;
    }
    IdatReader reader(input, png.idats, png.zlib_size, cancel);
    std::size_t written = 0;
    while (written < out.size()) {
        if (is_cancelled(cancel)) {
            return false;
        }
        const std::uint64_t at = offset + written;
        auto it = std::upper_bound(
            png.raw_spans.begin(), png.raw_spans.end(), at,
            [](std::uint64_t value, const RawSpan& span) {
                return value < span.raw_offset;
            });
        if (it == png.raw_spans.begin()) {
            return false;
        }
        --it;
        if (at < it->raw_offset || at - it->raw_offset >= it->length) {
            return false;
        }
        const std::uint64_t within = at - it->raw_offset;
        const std::size_t count = static_cast<std::size_t>(
            std::min<std::uint64_t>(it->length - within, out.size() - written));
        if (!reader.read(it->zlib_offset + within, out.subspan(written, count))) {
            return false;
        }
        written += count;
    }
    return true;
}

[[nodiscard]] bool raw_to_file(const PngInfo& png, std::uint64_t raw_offset,
                               std::uint64_t& file_offset) noexcept {
    auto raw = std::upper_bound(
        png.raw_spans.begin(), png.raw_spans.end(), raw_offset,
        [](std::uint64_t value, const RawSpan& span) { return value < span.raw_offset; });
    if (raw == png.raw_spans.begin()) {
        return false;
    }
    --raw;
    if (raw_offset < raw->raw_offset || raw_offset - raw->raw_offset >= raw->length) {
        return false;
    }
    const std::uint64_t zoff = raw->zlib_offset + (raw_offset - raw->raw_offset);
    auto idat = std::upper_bound(
        png.idats.begin(), png.idats.end(), zoff,
        [](std::uint64_t value, const IdatSpan& span) { return value < span.zlib_offset; });
    if (idat == png.idats.begin()) {
        return false;
    }
    --idat;
    if (zoff < idat->zlib_offset || zoff - idat->zlib_offset >= idat->length) {
        return false;
    }
    file_offset = idat->file_offset + (zoff - idat->zlib_offset);
    return true;
}

[[nodiscard]] std::uint8_t paeth(std::uint8_t a, std::uint8_t b,
                                 std::uint8_t c) noexcept {
    const int p = static_cast<int>(a) + static_cast<int>(b) - static_cast<int>(c);
    const int pa = std::abs(p - static_cast<int>(a));
    const int pb = std::abs(p - static_cast<int>(b));
    const int pc = std::abs(p - static_cast<int>(c));
    if (pa <= pb && pa <= pc) {
        return a;
    }
    return pb <= pc ? b : c;
}

[[nodiscard]] bool unfilter(std::span<const std::byte> filtered,
                            std::span<const std::byte> previous, std::uint16_t bpp,
                            std::span<std::byte> raw,
                            const std::atomic_bool* cancel = nullptr) noexcept {
    const std::uint8_t filter = std::to_integer<std::uint8_t>(filtered[0]);
    raw[0] = filtered[0];
    for (std::size_t i = 0; i + 1 < filtered.size(); ++i) {
        if ((i & 0xFFFFu) == 0 && is_cancelled(cancel)) {
            return false;
        }
        const std::uint8_t value = std::to_integer<std::uint8_t>(filtered[i + 1]);
        const std::uint8_t left =
            i >= bpp ? std::to_integer<std::uint8_t>(raw[i + 1 - bpp]) : 0;
        const std::uint8_t up =
            i < previous.size() ? std::to_integer<std::uint8_t>(previous[i]) : 0;
        const std::uint8_t upper_left =
            i >= bpp && i - bpp < previous.size()
                ? std::to_integer<std::uint8_t>(previous[i - bpp])
                : 0;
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
        raw[i + 1] = static_cast<std::byte>(static_cast<std::uint8_t>(value + predictor));
    }
    return !is_cancelled(cancel);
}

void filter_row(std::span<const std::byte> raw, std::span<const std::byte> previous,
                std::uint16_t bpp, std::span<std::byte> filtered) noexcept {
    const std::uint8_t filter = std::to_integer<std::uint8_t>(raw[0]);
    filtered[0] = raw[0];
    for (std::size_t i = 0; i + 1 < raw.size(); ++i) {
        const std::uint8_t value = std::to_integer<std::uint8_t>(raw[i + 1]);
        const std::uint8_t left =
            i >= bpp ? std::to_integer<std::uint8_t>(raw[i + 1 - bpp]) : 0;
        const std::uint8_t up =
            i < previous.size() ? std::to_integer<std::uint8_t>(previous[i]) : 0;
        const std::uint8_t upper_left =
            i >= bpp && i - bpp < previous.size()
                ? std::to_integer<std::uint8_t>(previous[i - bpp])
                : 0;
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
        filtered[i + 1] = static_cast<std::byte>(static_cast<std::uint8_t>(value - predictor));
    }
}

[[nodiscard]] bool permute_rgb16_row(std::span<const std::byte> interleaved,
                                     std::span<std::byte> permuted) noexcept {
    if (interleaved.size() != permuted.size() || interleaved.size() < 7 ||
        ((interleaved.size() - 1) % 6) != 0) {
        return false;
    }
    permuted[0] = interleaved[0];
    const std::size_t pixel_bytes = interleaved.size() - 1;
    const std::size_t half = pixel_bytes / 2;
    for (std::size_t i = 0; i < half; ++i) {
        permuted[1 + i] = interleaved[1 + 2 * i];
        permuted[1 + half + i] = interleaved[2 + 2 * i];
    }
    return true;
}

[[nodiscard]] bool inverse_permute_rgb16_row(std::span<const std::byte> permuted,
                                             std::span<std::byte> interleaved) noexcept {
    if (interleaved.size() != permuted.size() || interleaved.size() < 7 ||
        ((interleaved.size() - 1) % 6) != 0) {
        return false;
    }
    interleaved[0] = permuted[0];
    const std::size_t pixel_bytes = interleaved.size() - 1;
    const std::size_t half = pixel_bytes / 2;
    for (std::size_t i = 0; i < half; ++i) {
        interleaved[1 + 2 * i] = permuted[1 + i];
        interleaved[2 + 2 * i] = permuted[1 + half + i];
    }
    return true;
}

[[nodiscard]] bool build_rows(std::ifstream& input, PngInfo& png,
                              const std::atomic_bool* cancel) {
    constexpr std::array<std::uint32_t, 7> x0{0, 4, 0, 2, 0, 1, 0};
    constexpr std::array<std::uint32_t, 7> y0{0, 0, 4, 0, 2, 0, 1};
    constexpr std::array<std::uint32_t, 7> dx{8, 8, 4, 4, 2, 2, 1};
    constexpr std::array<std::uint32_t, 7> dy{8, 8, 8, 4, 4, 2, 2};
    const std::uint8_t channels = channels_for(png.color);
    const std::uint8_t passes = png.interlace == 0 ? 1 : 7;
    const std::uint64_t expected_raw_size = png.raw_size;
    std::uint64_t total_rows = 0;
    for (std::uint8_t pass = 0; pass < passes; ++pass) {
        if (is_cancelled(cancel)) {
            return false;
        }
        const std::uint32_t start_x = png.interlace == 0 ? 0 : x0[pass];
        const std::uint32_t start_y = png.interlace == 0 ? 0 : y0[pass];
        const std::uint32_t step_x = png.interlace == 0 ? 1 : dx[pass];
        const std::uint32_t step_y = png.interlace == 0 ? 1 : dy[pass];
        const std::uint32_t pass_width =
            png.width <= start_x ? 0 : (png.width - start_x + step_x - 1) / step_x;
        const std::uint32_t pass_height =
            png.height <= start_y ? 0 : (png.height - start_y + step_y - 1) / step_y;
        if (pass_width == 0 || pass_height == 0) {
            continue;
        }
        if (pass_height > kMaxPngPlanOps - total_rows) {
            return false;
        }
        total_rows += pass_height;
    }

    std::uint64_t raw_cursor = 0;
    std::vector<std::byte> previous;
    std::vector<std::byte> filtered;
    std::vector<std::byte> current;

    for (std::uint8_t pass = 0; pass < passes; ++pass) {
        if (is_cancelled(cancel)) {
            return false;
        }
        const std::uint32_t start_x = png.interlace == 0 ? 0 : x0[pass];
        const std::uint32_t start_y = png.interlace == 0 ? 0 : y0[pass];
        const std::uint32_t step_x = png.interlace == 0 ? 1 : dx[pass];
        const std::uint32_t step_y = png.interlace == 0 ? 1 : dy[pass];
        const std::uint32_t pass_width =
            png.width <= start_x ? 0 : (png.width - start_x + step_x - 1) / step_x;
        const std::uint32_t pass_height =
            png.height <= start_y ? 0 : (png.height - start_y + step_y - 1) / step_y;
        if (pass_width == 0 || pass_height == 0) {
            continue;
        }
        std::uint32_t row_bytes = 0;
        std::uint16_t bpp = 0;
        if (!row_bytes_for(pass_width, channels, png.depth, row_bytes, bpp) ||
            row_bytes > kMaxPngCheckpointSize) {
            return false;
        }
        previous.assign(row_bytes, std::byte{0});
        filtered.resize(static_cast<std::size_t>(row_bytes) + 1);
        current.resize(static_cast<std::size_t>(row_bytes) + 1);
        for (std::uint32_t row = 0; row < pass_height; ++row) {
            if (is_cancelled(cancel)) {
                return false;
            }
            if (raw_cursor > png.raw_size || filtered.size() > png.raw_size - raw_cursor) {
                return false;
            }
            if (!read_raw(input, png, raw_cursor, filtered, cancel)) {
                return false;
            }
            const std::uint8_t filter = std::to_integer<std::uint8_t>(filtered[0]);
            if (filter > 4) {
                return false;
            }
            std::uint64_t source_offset = 0;
            if (!raw_to_file(png, raw_cursor, source_offset)) {
                return false;
            }
            if (png.rows.size() >= kMaxPngPlanOps) {
                return false;
            }
            png.rows.push_back({raw_cursor, source_offset, row_bytes, pass_width, pass_height,
                                row, bpp, pass, filter});
            if (!unfilter(filtered, previous, bpp, current, cancel)) {
                return false;
            }
            std::copy(current.begin() + 1, current.end(), previous.begin());
            raw_cursor += filtered.size();
        }
    }
    return raw_cursor == expected_raw_size && !png.rows.empty();
}

}  // namespace

namespace {

struct RowRecord {
    std::uint64_t raw_offset = 0;
    std::uint32_t row_bytes = 0;
    std::uint32_t pass_width = 0;
    std::uint32_t pass_height = 0;
    std::uint32_t pass_row = 0;
    std::uint16_t bpp = 0;
    std::uint8_t pass = 0;
    std::uint8_t filter = 0;
};

struct OutputOp {
    std::uint64_t output_offset = 0;
    std::uint64_t length = 0;
    std::uint32_t row_index = std::numeric_limits<std::uint32_t>::max();
    std::uint32_t row_offset = 0;
    std::uint8_t kind = 0;  // 0 literal, 1 row slice
};

struct SegmentContext {
    std::uint64_t source_offset = 0;
    std::uint64_t source_length = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint8_t depth = 0;
    std::uint8_t color = 0;
    std::uint8_t interlace = 0;
    std::uint8_t schema_version = 1;
    std::uint8_t layout_id = 0;
    std::vector<std::byte> checkpoint;
    std::vector<RowRecord> rows;
    std::vector<OutputOp> ops;
};

struct PhysicalRawSpan {
    std::uint64_t file_offset = 0;
    std::uint64_t raw_offset = 0;
    std::uint64_t length = 0;
};

void put_u16(std::vector<std::byte>& out, std::uint16_t value) {
    out.push_back(static_cast<std::byte>(value & 0xFFu));
    out.push_back(static_cast<std::byte>((value >> 8) & 0xFFu));
}

void put_u32(std::vector<std::byte>& out, std::uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<std::byte>((value >> shift) & 0xFFu));
    }
}

void put_u64(std::vector<std::byte>& out, std::uint64_t value) {
    for (unsigned shift = 0; shift < 64; shift += 8) {
        out.push_back(static_cast<std::byte>((value >> shift) & 0xFFu));
    }
}

[[nodiscard]] bool get_u16(std::span<const std::byte> in, std::size_t& cursor,
                           std::uint16_t& value) noexcept {
    if (cursor > in.size() || in.size() - cursor < 2) {
        return false;
    }
    value = static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(in[cursor])) |
            static_cast<std::uint16_t>(
                static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(in[cursor + 1])) << 8);
    cursor += 2;
    return true;
}

[[nodiscard]] bool get_u32(std::span<const std::byte> in, std::size_t& cursor,
                           std::uint32_t& value) noexcept {
    if (cursor > in.size() || in.size() - cursor < 4) {
        return false;
    }
    value = 0;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        value |= static_cast<std::uint32_t>(
                     std::to_integer<std::uint8_t>(in[cursor++]))
                 << shift;
    }
    return true;
}

[[nodiscard]] bool get_u64(std::span<const std::byte> in, std::size_t& cursor,
                           std::uint64_t& value) noexcept {
    if (cursor > in.size() || in.size() - cursor < 8) {
        return false;
    }
    value = 0;
    for (unsigned shift = 0; shift < 64; shift += 8) {
        value |= static_cast<std::uint64_t>(
                     std::to_integer<std::uint8_t>(in[cursor++]))
                 << shift;
    }
    return true;
}

[[nodiscard]] bool serialized_context_size(const SegmentContext& context,
                                           std::uint8_t schema_version,
                                           std::uint64_t& size) noexcept {
    constexpr std::uint64_t kSchema1FixedSize = 5 + 8 + 8 + 4 + 4 + 3 + 4 + 4 + 4;
    if ((schema_version != 1 && schema_version != 2) ||
        context.rows.size() > std::numeric_limits<std::uint64_t>::max() / 28 ||
        context.ops.size() > std::numeric_limits<std::uint64_t>::max() / 25) {
        return false;
    }
    size = kSchema1FixedSize + (schema_version == 2 ? 1 : 0);
    return add_u64(size, context.checkpoint.size(), size) &&
           add_u64(size, static_cast<std::uint64_t>(context.rows.size()) * 28, size) &&
           add_u64(size, static_cast<std::uint64_t>(context.ops.size()) * 25, size);
}

[[nodiscard]] bool serialize_context(const SegmentContext& context,
                                     const std::atomic_bool* cancel,
                                     std::uint64_t expected_size,
                                     std::vector<std::byte>& out,
                                     std::uint8_t schema_version = 1,
                                     std::uint8_t layout_id = 0) {
    if (expected_size > std::numeric_limits<std::size_t>::max()) {
        return false;
    }
    out.reserve(static_cast<std::size_t>(expected_size));
    if (out.capacity() != expected_size) {
        return false;
    }
    out.insert(out.end(), {std::byte{'M'}, std::byte{'2'}, std::byte{'P'}, std::byte{'N'}});
    out.push_back(static_cast<std::byte>(schema_version));
    if (schema_version == 2) {
        out.push_back(static_cast<std::byte>(layout_id));
    }
    put_u64(out, context.source_offset);
    put_u64(out, context.source_length);
    put_u32(out, context.width);
    put_u32(out, context.height);
    out.push_back(static_cast<std::byte>(context.depth));
    out.push_back(static_cast<std::byte>(context.color));
    out.push_back(static_cast<std::byte>(context.interlace));
    put_u32(out, static_cast<std::uint32_t>(context.rows.size()));
    put_u32(out, static_cast<std::uint32_t>(context.ops.size()));
    put_u32(out, static_cast<std::uint32_t>(context.checkpoint.size()));
    out.insert(out.end(), context.checkpoint.begin(), context.checkpoint.end());
    for (const RowRecord& row : context.rows) {
        if (is_cancelled(cancel)) {
            return false;
        }
        out.push_back(static_cast<std::byte>(row.pass));
        out.push_back(static_cast<std::byte>(row.filter));
        put_u16(out, row.bpp);
        put_u32(out, row.pass_row);
        put_u32(out, row.row_bytes);
        put_u32(out, row.pass_width);
        put_u32(out, row.pass_height);
        put_u64(out, row.raw_offset);
    }
    for (const OutputOp& op : context.ops) {
        if (is_cancelled(cancel)) {
            return false;
        }
        out.push_back(static_cast<std::byte>(op.kind));
        put_u64(out, op.output_offset);
        put_u64(out, op.length);
        put_u32(out, op.row_index);
        put_u32(out, op.row_offset);
    }
    return out.size() == expected_size && out.capacity() == expected_size;
}

[[nodiscard]] Status parse_context(std::span<const std::byte> bytes, SegmentContext& out) {
    constexpr std::size_t kFixedSize = 5 + 8 + 8 + 4 + 4 + 3 + 4 + 4 + 4;
    if (bytes.size() < kFixedSize) {
        return Status::kTruncated;
    }
    if (bytes[0] != std::byte{'M'} || bytes[1] != std::byte{'2'} ||
        bytes[2] != std::byte{'P'} || bytes[3] != std::byte{'N'}) {
        return Status::kInvalid;
    }
    const std::uint8_t schema_version = std::to_integer<std::uint8_t>(bytes[4]);
    if (schema_version != 1 && schema_version != 2) {
        return Status::kUnsupported;
    }
    std::size_t cursor = 5;
    SegmentContext context;
    context.schema_version = schema_version;
    if (schema_version == 2) {
        if (cursor >= bytes.size()) {
            return Status::kTruncated;
        }
        context.layout_id = std::to_integer<std::uint8_t>(bytes[cursor++]);
        if (context.layout_id != 1) {
            return Status::kUnsupported;
        }
    }
    std::uint32_t row_count = 0;
    std::uint32_t op_count = 0;
    std::uint32_t checkpoint_size = 0;
    if (!get_u64(bytes, cursor, context.source_offset) ||
        !get_u64(bytes, cursor, context.source_length) ||
        !get_u32(bytes, cursor, context.width) ||
        !get_u32(bytes, cursor, context.height)) {
        return Status::kTruncated;
    }
    if (bytes.size() - cursor < 3) {
        return Status::kTruncated;
    }
    context.depth = std::to_integer<std::uint8_t>(bytes[cursor++]);
    context.color = std::to_integer<std::uint8_t>(bytes[cursor++]);
    context.interlace = std::to_integer<std::uint8_t>(bytes[cursor++]);
    if (!get_u32(bytes, cursor, row_count) || !get_u32(bytes, cursor, op_count) ||
        !get_u32(bytes, cursor, checkpoint_size)) {
        return Status::kTruncated;
    }
    if (context.source_length == 0 || context.source_length > kMaxPngSegmentSize ||
        context.source_length > std::numeric_limits<std::size_t>::max() ||
        context.width == 0 || context.height == 0 || !valid_depth(context.color, context.depth) ||
        context.interlace > 1 || row_count == 0 || op_count == 0 ||
        row_count > kMaxPngPlanOps || op_count > kMaxPngPlanOps ||
        checkpoint_size > kMaxPngCheckpointSize) {
        return Status::kInvalid;
    }
    if (schema_version == 2) {
        std::uint32_t expected_row_bytes = 0;
        std::uint16_t expected_bpp = 0;
        if (context.color != 2 || context.depth != 16 || context.interlace != 0 ||
            !row_bytes_for(context.width, 3, 16, expected_row_bytes, expected_bpp) ||
            expected_row_bytes > kMaxPngCheckpointSize || row_count > context.height) {
            return Status::kInvalid;
        }
    }
    if (checkpoint_size > bytes.size() - cursor) {
        return Status::kTruncated;
    }
    context.checkpoint.assign(bytes.begin() + static_cast<std::ptrdiff_t>(cursor),
                              bytes.begin() + static_cast<std::ptrdiff_t>(cursor + checkpoint_size));
    cursor += checkpoint_size;
    constexpr std::size_t kRowRecordSize = 28;
    constexpr std::size_t kOpRecordSize = 25;
    if (row_count > (bytes.size() - cursor) / kRowRecordSize) {
        return Status::kTruncated;
    }
    context.rows.resize(row_count);
    std::uint64_t previous_raw_end = 0;
    std::uint8_t previous_pass = 0;
    std::uint32_t previous_pass_row = 0;
    for (RowRecord& row : context.rows) {
        if (bytes.size() - cursor < kRowRecordSize) {
            return Status::kTruncated;
        }
        row.pass = std::to_integer<std::uint8_t>(bytes[cursor++]);
        row.filter = std::to_integer<std::uint8_t>(bytes[cursor++]);
        if (!get_u16(bytes, cursor, row.bpp) || !get_u32(bytes, cursor, row.pass_row) ||
            !get_u32(bytes, cursor, row.row_bytes) || !get_u32(bytes, cursor, row.pass_width) ||
            !get_u32(bytes, cursor, row.pass_height) || !get_u64(bytes, cursor, row.raw_offset)) {
            return Status::kTruncated;
        }
        if (row.pass > (context.interlace == 0 ? 0 : 6) || row.filter > 4 || row.bpp == 0 ||
            row.row_bytes == 0 || row.row_bytes > kMaxPngCheckpointSize ||
            row.pass_width == 0 || row.pass_height == 0 || row.pass_row >= row.pass_height ||
            row.raw_offset > std::numeric_limits<std::uint64_t>::max() -
                                 static_cast<std::uint64_t>(row.row_bytes) - 1 ||
            (row.raw_offset < previous_raw_end && &row != &context.rows.front())) {
            return Status::kInvalid;
        }
        constexpr std::array<std::uint32_t, 7> x0{0, 4, 0, 2, 0, 1, 0};
        constexpr std::array<std::uint32_t, 7> y0{0, 0, 4, 0, 2, 0, 1};
        constexpr std::array<std::uint32_t, 7> dx{8, 8, 4, 4, 2, 2, 1};
        constexpr std::array<std::uint32_t, 7> dy{8, 8, 8, 4, 4, 2, 2};
        const std::uint32_t sx = context.interlace == 0 ? 0 : x0[row.pass];
        const std::uint32_t sy = context.interlace == 0 ? 0 : y0[row.pass];
        const std::uint32_t stepx = context.interlace == 0 ? 1 : dx[row.pass];
        const std::uint32_t stepy = context.interlace == 0 ? 1 : dy[row.pass];
        const std::uint32_t pass_width =
            context.width <= sx ? 0 : (context.width - sx + stepx - 1) / stepx;
        const std::uint32_t pass_height =
            context.height <= sy ? 0 : (context.height - sy + stepy - 1) / stepy;
        std::uint32_t expected_row_bytes = 0;
        std::uint16_t expected_bpp = 0;
        if (pass_width == 0 || pass_height == 0 ||
            !row_bytes_for(pass_width, channels_for(context.color), context.depth,
                           expected_row_bytes, expected_bpp) ||
            row.pass_width != pass_width || row.pass_height != pass_height ||
            row.row_bytes != expected_row_bytes || row.bpp != expected_bpp) {
            return Status::kInvalid;
        }
        if (&row != &context.rows.front()) {
            if (row.raw_offset != previous_raw_end ||
                (row.pass == previous_pass && row.pass_row != previous_pass_row + 1) ||
                (row.pass != previous_pass &&
                 (row.pass <= previous_pass || row.pass_row != 0))) {
                return Status::kInvalid;
            }
        }
        previous_raw_end = row.raw_offset + static_cast<std::uint64_t>(row.row_bytes) + 1;
        previous_pass = row.pass;
        previous_pass_row = row.pass_row;
    }
    if (op_count > (bytes.size() - cursor) / kOpRecordSize ||
        static_cast<std::uint64_t>(op_count) * kOpRecordSize != bytes.size() - cursor) {
        return Status::kInvalid;
    }
    context.ops.resize(op_count);
    std::vector<std::uint64_t> row_coverage(row_count, 0);
    std::uint64_t output_covered = 0;
    std::uint32_t previous_row_op = 0;
    bool have_row_op = false;
    for (OutputOp& op : context.ops) {
        op.kind = std::to_integer<std::uint8_t>(bytes[cursor++]);
        if (!get_u64(bytes, cursor, op.output_offset) || !get_u64(bytes, cursor, op.length) ||
            !get_u32(bytes, cursor, op.row_index) || !get_u32(bytes, cursor, op.row_offset)) {
            return Status::kTruncated;
        }
        if (op.length == 0 || op.output_offset != output_covered ||
            op.length > context.source_length - output_covered) {
            return Status::kInvalid;
        }
        output_covered += op.length;
        if (op.kind == 0) {
            if (op.row_index != std::numeric_limits<std::uint32_t>::max() || op.row_offset != 0) {
                return Status::kInvalid;
            }
        } else if (op.kind == 1) {
            if (op.row_index >= context.rows.size()) {
                return Status::kInvalid;
            }
            if (have_row_op && op.row_index < previous_row_op) {
                return Status::kInvalid;
            }
            previous_row_op = op.row_index;
            have_row_op = true;
            const RowRecord& row = context.rows[op.row_index];
            const std::uint64_t row_size = static_cast<std::uint64_t>(row.row_bytes) + 1;
            if (op.row_offset != row_coverage[op.row_index] ||
                op.row_offset > row_size || op.length > row_size - op.row_offset) {
                return Status::kInvalid;
            }
            row_coverage[op.row_index] += op.length;
        } else {
            return Status::kUnsupported;
        }
    }
    if (output_covered != context.source_length) {
        return Status::kInvalid;
    }
    for (std::size_t i = 0; i < context.rows.size(); ++i) {
        if (row_coverage[i] != static_cast<std::uint64_t>(context.rows[i].row_bytes) + 1) {
            return Status::kInvalid;
        }
    }
    if (context.source_offset > std::numeric_limits<std::uint64_t>::max() -
                                   context.source_length) {
        return Status::kInvalid;
    }
    const RowRecord& first = context.rows.front();
    if ((first.pass_row == 0 && !context.checkpoint.empty()) ||
        (first.pass_row != 0 && context.checkpoint.size() != first.row_bytes)) {
        return Status::kInvalid;
    }
    out = std::move(context);
    return Status::kOk;
}

[[nodiscard]] std::vector<std::vector<const OutputOp*>> group_row_ops(
    const SegmentContext& context) {
    std::vector<std::vector<const OutputOp*>> grouped(context.rows.size());
    for (const OutputOp& op : context.ops) {
        if (op.kind == 1) {
            grouped[op.row_index].push_back(&op);
        }
    }
    return grouped;
}

[[nodiscard]] bool read_adler(std::ifstream& input, const PngInfo& png,
                             const std::atomic_bool* cancel) {
    IdatReader reader(input, png.idats, png.zlib_size, cancel);
    std::uint32_t a = 1;
    std::uint32_t b = 0;
    std::array<std::byte, kIoBufferSize> buffer{};
    for (const RawSpan& raw : png.raw_spans) {
        if (is_cancelled(cancel)) {
            return false;
        }
        std::uint64_t consumed = 0;
        while (consumed < raw.length) {
            if (is_cancelled(cancel)) {
                return false;
            }
            const std::size_t count = static_cast<std::size_t>(
                std::min<std::uint64_t>(buffer.size(), raw.length - consumed));
            if (!reader.read(raw.zlib_offset + consumed,
                             std::span<std::byte>(buffer).first(count))) {
                return false;
            }
            for (std::size_t i = 0; i < count; ++i) {
                a += std::to_integer<std::uint8_t>(buffer[i]);
                if (a >= 65521) {
                    a -= 65521;
                }
                b += a;
                if (b >= 65521) {
                    b %= 65521;
                }
            }
            consumed += count;
        }
    }
    std::array<std::byte, 4> expected{};
    if (!reader.read(png.zlib_size - 4, expected)) {
        return false;
    }
    const std::uint32_t checksum = (b << 16) | a;
    return checksum == be32(expected.data());
}

[[nodiscard]] bool inspect_png(std::ifstream& input, std::uint64_t file_size, PngInfo& png,
                               const std::atomic_bool* cancel) {
    if (file_size > kMaxPngFileSize) {
        return false;
    }
    if (is_cancelled(cancel) || !scan_chunks(input, file_size, png, cancel) || png.idats.empty() ||
        (png.color == 3 &&
         (!png.has_plte || png.palette_entries > (1u << png.depth)))) {
        return false;
    }
    png.zlib_size = 0;
    for (const IdatSpan& span : png.idats) {
        if (is_cancelled(cancel)) {
            return false;
        }
        if (!add_u64(png.zlib_size, span.length, png.zlib_size)) {
            return false;
        }
    }
    if (!zlib_raw_spans(input, png, cancel) || !read_adler(input, png, cancel)) {
        return false;
    }
    const std::uint64_t raw_from_deflate = png.raw_size;
    if (!build_rows(input, png, cancel) || raw_from_deflate != png.raw_size) {
        return false;
    }
    return true;
}

[[nodiscard]] bool build_physical_spans(const PngInfo& png,
                                        std::vector<PhysicalRawSpan>& out,
                                        const std::atomic_bool* cancel) {
    std::size_t idat_index = 0;
    for (const RawSpan& raw : png.raw_spans) {
        if (is_cancelled(cancel)) {
            return false;
        }
        std::uint64_t raw_end = 0;
        if (!add_u64(raw.zlib_offset, raw.length, raw_end)) {
            return false;
        }
        while (idat_index < png.idats.size()) {
            if (is_cancelled(cancel)) {
                return false;
            }
            std::uint64_t idat_end = 0;
            if (!add_u64(png.idats[idat_index].zlib_offset, png.idats[idat_index].length,
                         idat_end)) {
                return false;
            }
            if (idat_end > raw.zlib_offset) {
                break;
            }
            ++idat_index;
        }
        for (std::size_t i = idat_index; i < png.idats.size(); ++i) {
            if (is_cancelled(cancel)) {
                return false;
            }
            const IdatSpan& idat = png.idats[i];
            if (idat.zlib_offset >= raw_end) {
                break;
            }
            const std::uint64_t idat_end = idat.zlib_offset + idat.length;
            const std::uint64_t begin = std::max(raw.zlib_offset, idat.zlib_offset);
            const std::uint64_t end = std::min(raw_end, idat_end);
            if (begin < end) {
                out.push_back({idat.file_offset + (begin - idat.zlib_offset),
                               raw.raw_offset + (begin - raw.zlib_offset), end - begin});
            }
        }
    }
    return !out.empty();
}

[[nodiscard]] bool choose_boundaries(const PngInfo& png, std::uint64_t file_size,
                                     std::uint64_t max_segment_size,
                                     std::vector<std::uint64_t>& boundaries,
                                     const std::atomic_bool* cancel) {
    boundaries.clear();
    boundaries.push_back(0);
    std::uint64_t start = 0;
    std::size_t row_cursor = 0;
    while (file_size - start > max_segment_size) {
        if (is_cancelled(cancel)) {
            return false;
        }
        const std::uint64_t limit = start + max_segment_size;
        std::size_t candidate = row_cursor;
        while (candidate < png.rows.size() && png.rows[candidate].file_offset <= start) {
            if (is_cancelled(cancel)) {
                return false;
            }
            ++candidate;
        }
        std::size_t last = candidate;
        while (last < png.rows.size() && png.rows[last].file_offset <= limit) {
            if (is_cancelled(cancel)) {
                return false;
            }
            ++last;
        }
        if (last == candidate) {
            return false;
        }
        const std::size_t boundary_row = last - 1;
        const std::uint64_t next = png.rows[boundary_row].file_offset;
        if (next <= start || next - start > max_segment_size) {
            return false;
        }
        boundaries.push_back(next);
        start = next;
        row_cursor = boundary_row;
    }
    if (file_size <= start || file_size - start > max_segment_size) {
        return false;
    }
    boundaries.push_back(file_size);
    return boundaries.size() >= 2;
}

void discard_schema2_contexts(std::vector<PngSegment>& segments) noexcept {
    for (PngSegment& segment : segments) {
        std::vector<std::byte>().swap(segment.alternate_context);
    }
}

[[nodiscard]] bool make_contexts(const PngInfo& png, std::uint64_t file_size,
                                 std::uint64_t max_segment_size,
                                 std::vector<PhysicalRawSpan>& physical_spans,
                                 std::ifstream& input, std::vector<PngSegment>& segments,
                                 const std::atomic_bool* cancel) {
    std::vector<std::uint64_t> boundaries;
    if (!choose_boundaries(png, file_size, max_segment_size, boundaries, cancel)) {
        return false;
    }
    const std::size_t segment_count = boundaries.size() - 1;
    segments.resize(segment_count);
    std::vector<std::size_t> first_rows(segment_count, png.rows.size());
    std::vector<SegmentContext> contexts(segment_count);
    std::uint64_t retained_context_capacity = 0;
    std::uint64_t schema1_context_capacity = 0;
    bool schema2_candidate_enabled =
        png.color == 2 && png.depth == 16 && png.interlace == 0;
    for (std::size_t index = 0; index < segment_count; ++index) {
        if (is_cancelled(cancel)) {
            return false;
        }
        const std::uint64_t begin = boundaries[index];
        const std::uint64_t end = boundaries[index + 1];
        if (begin >= end || end - begin > max_segment_size) {
            return false;
        }
        segments[index].file_offset = begin;
        segments[index].source_length = end - begin;
        SegmentContext& context = contexts[index];
        context.source_offset = begin;
        context.source_length = end - begin;
        context.width = png.width;
        context.height = png.height;
        context.depth = png.depth;
        context.color = png.color;
        context.interlace = png.interlace;
        const auto first = std::lower_bound(
            png.rows.begin(), png.rows.end(), begin,
            [](const RowInfo& row, std::uint64_t offset) { return row.file_offset < offset; });
        const auto last = std::lower_bound(
            png.rows.begin(), png.rows.end(), end,
            [](const RowInfo& row, std::uint64_t offset) { return row.file_offset < offset; });
        if (first == last) {
            return false;  // A transformable range must contain complete scanlines.
        }
        first_rows[index] = static_cast<std::size_t>(first - png.rows.begin());
        context.rows.reserve(static_cast<std::size_t>(last - first));
        for (auto row = first; row != last; ++row) {
            if (is_cancelled(cancel)) {
                return false;
            }
            context.rows.push_back({row->raw_offset, row->row_bytes, row->pass_width,
                                    row->pass_height, row->pass_row, row->bpp, row->pass,
                                    row->filter});
        }
    }

    // Generate the one restart row needed by each block. This second bounded
    // pass avoids retaining a copy of every unfiltered row in memory.
    std::vector<std::size_t> boundary_rows = first_rows;
    std::vector<std::byte> previous;
    std::vector<std::byte> filtered;
    std::vector<std::byte> current;
    for (std::size_t row_index = 0; row_index < png.rows.size(); ++row_index) {
        if (is_cancelled(cancel)) {
            return false;
        }
        const RowInfo& row = png.rows[row_index];
        if (row.pass_row == 0) {
            previous.assign(row.row_bytes, std::byte{0});
        }
        filtered.resize(static_cast<std::size_t>(row.row_bytes) + 1);
        current.resize(filtered.size());
        if (!read_raw(input, png, row.raw_offset, filtered, cancel)) {
            return false;
        }
        if (!unfilter(filtered, previous, row.bpp, current, cancel)) {
            return false;
        }
        for (std::size_t segment_index = 0; segment_index < segment_count; ++segment_index) {
            if (is_cancelled(cancel)) {
                return false;
            }
            if (boundary_rows[segment_index] == row_index && row.pass_row != 0) {
                contexts[segment_index].checkpoint = previous;
            }
        }
        std::copy(current.begin() + 1, current.end(), previous.begin());
    }

    for (std::size_t segment_index = 0; segment_index < segment_count; ++segment_index) {
        if (is_cancelled(cancel)) {
            return false;
        }
        SegmentContext& context = contexts[segment_index];
        std::vector<std::uint64_t> row_coverage(context.rows.size(), 0);
        std::uint64_t cursor = context.source_offset;
        std::uint32_t op_count = 0;
        auto push_literal = [&](std::uint64_t begin, std::uint64_t length) {
            if (length == 0) {
                return true;
            }
            if (++op_count > kMaxPngPlanOps) {
                return false;
            }
            context.ops.push_back({begin - context.source_offset, length,
                                  std::numeric_limits<std::uint32_t>::max(), 0, 0});
            return true;
        };
        for (const PhysicalRawSpan& physical : physical_spans) {
            if (is_cancelled(cancel)) {
                return false;
            }
            std::uint64_t physical_end = 0;
            if (!add_u64(physical.file_offset, physical.length, physical_end)) {
                return false;
            }
            if (physical_end <= context.source_offset || physical.file_offset >=
                                                               context.source_offset +
                                                                   context.source_length) {
                continue;
            }
            const std::uint64_t begin = std::max(physical.file_offset, context.source_offset);
            const std::uint64_t end = std::min(physical_end,
                                               context.source_offset + context.source_length);
            if (begin < cursor || begin >= end || !push_literal(cursor, begin - cursor)) {
                return false;
            }
            cursor = begin;
            std::uint64_t raw_cursor =
                physical.raw_offset + (begin - physical.file_offset);
            while (cursor < end) {
                if (is_cancelled(cancel)) {
                    return false;
                }
                auto row = std::upper_bound(
                    png.rows.begin(), png.rows.end(), raw_cursor,
                    [](std::uint64_t offset, const RowInfo& candidate) {
                        return offset < candidate.raw_offset;
                    });
                if (row == png.rows.begin()) {
                    return false;
                }
                --row;
                const std::uint64_t row_size =
                    static_cast<std::uint64_t>(row->row_bytes) + 1;
                if (raw_cursor < row->raw_offset ||
                    raw_cursor - row->raw_offset >= row_size) {
                    return false;  // raw byte is outside the expected scanline stream
                }
                const std::size_t global_row =
                    static_cast<std::size_t>(row - png.rows.begin());
                const std::size_t local_row = global_row - first_rows[segment_index];
                if (global_row < first_rows[segment_index] ||
                    local_row >= context.rows.size()) {
                    return false;
                }
                const std::uint64_t row_remaining =
                    row_size - (raw_cursor - row->raw_offset);
                const std::uint64_t count = std::min<std::uint64_t>(end - cursor, row_remaining);
                if (count == 0 || ++op_count > kMaxPngPlanOps) {
                    return false;
                }
                const std::uint32_t row_offset =
                    static_cast<std::uint32_t>(raw_cursor - row->raw_offset);
                if (row_offset != row_coverage[local_row]) {
                    return false;
                }
                context.ops.push_back({cursor - context.source_offset, count,
                                       static_cast<std::uint32_t>(local_row), row_offset, 1});
                row_coverage[local_row] += count;
                cursor += count;
                raw_cursor += count;
            }
        }
        const std::uint64_t end = context.source_offset + context.source_length;
        if (!push_literal(cursor, end - cursor)) {
            return false;
        }
        for (std::size_t row = 0; row < context.rows.size(); ++row) {
            if (is_cancelled(cancel)) {
                return false;
            }
            if (row_coverage[row] != static_cast<std::uint64_t>(context.rows[row].row_bytes) + 1) {
                return false;
            }
        }
        std::uint64_t context_size = 0;
        if (!serialized_context_size(context, 1, context_size) ||
            context_size > kMaxV2HeaderSize ||
            context_size > kMaxPngPlanBytes - retained_context_capacity) {
            return false;
        }
        std::vector<std::byte> serialized;
        if (!serialize_context(context, cancel, context_size, serialized) ||
            serialized.capacity() > kMaxPngPlanBytes - retained_context_capacity) {
            return false;
        }
        std::uint64_t next_capacity = 0;
        if (!add_u64(retained_context_capacity, serialized.capacity(), next_capacity) ||
            next_capacity > kMaxPngPlanBytes) {
            return false;
        }
        retained_context_capacity = next_capacity;
        if (!add_u64(schema1_context_capacity, serialized.capacity(),
                     schema1_context_capacity)) {
            return false;
        }
        segments[segment_index].context = std::move(serialized);
        if (is_cancelled(cancel)) {
            return false;
        }

        if (schema2_candidate_enabled) {
            std::uint64_t alternate_size = 0;
            std::uint64_t projected_capacity = 0;
            if (!serialized_context_size(context, 2, alternate_size) ||
                alternate_size > kMaxV2HeaderSize ||
                !add_u64(retained_context_capacity, alternate_size, projected_capacity) ||
                projected_capacity > kMaxPngPlanBytes) {
                discard_schema2_contexts(segments);
                retained_context_capacity = schema1_context_capacity;
                schema2_candidate_enabled = false;
                continue;
            }

            std::vector<std::byte> alternate;
            if (!serialize_context(context, cancel, alternate_size, alternate, 2, 1)) {
                if (is_cancelled(cancel)) {
                    return false;
                }
                discard_schema2_contexts(segments);
                retained_context_capacity = schema1_context_capacity;
                schema2_candidate_enabled = false;
                continue;
            }
            if (alternate.capacity() > kMaxPngPlanBytes - retained_context_capacity) {
                discard_schema2_contexts(segments);
                retained_context_capacity = schema1_context_capacity;
                schema2_candidate_enabled = false;
                continue;
            }
            retained_context_capacity += alternate.capacity();
            segments[segment_index].alternate_context = std::move(alternate);
        }
    }
    return true;
}

}  // namespace

Status plan_png_file(const std::filesystem::path& snapshot, std::uint64_t file_size,
                     PngPlan& out, std::uint64_t max_segment_size,
                     const std::atomic_bool* cancel) noexcept try {
    out = {};
    if (is_cancelled(cancel)) {
        return Status::kInvalid;
    }
    max_segment_size = std::min(max_segment_size, kMaxPngSegmentSize);
    if (max_segment_size == 0) {
        return Status::kInvalid;
    }
    std::ifstream input(snapshot, std::ios::binary);
    if (!input) {
        return Status::kInvalid;
    }
    PngInfo png;
    if (!inspect_png(input, file_size, png, cancel)) {
        if (is_cancelled(cancel)) {
            return Status::kInvalid;
        }
        return Status::kOk;  // Safe fallback is recipe 0.
    }
    std::vector<PhysicalRawSpan> physical_spans;
    if (!build_physical_spans(png, physical_spans, cancel)) {
        if (is_cancelled(cancel)) {
            return Status::kInvalid;
        }
        return Status::kOk;
    }
    std::vector<PngSegment> segments;
    if (!make_contexts(png, file_size, max_segment_size, physical_spans, input, segments,
                       cancel)) {
        if (is_cancelled(cancel)) {
            return Status::kInvalid;
        }
        return Status::kOk;
    }
    std::uint64_t next = 0;
    std::uint64_t total_context = 0;
    for (const PngSegment& segment : segments) {
        if (is_cancelled(cancel)) {
            return Status::kInvalid;
        }
        if (segment.file_offset != next || segment.source_length == 0 ||
            segment.source_length > max_segment_size ||
            !add_u64(next, segment.source_length, next)) {
            return Status::kOk;
        }
        if (!add_u64(total_context, segment.context.capacity(), total_context) ||
            total_context > kMaxPngPlanBytes) {
            return Status::kOk;
        }
        if (!segment.alternate_context.empty() &&
            (!add_u64(total_context, segment.alternate_context.capacity(), total_context) ||
             total_context > kMaxPngPlanBytes)) {
            return Status::kOk;
        }
    }
    if (next != file_size) {
        if (is_cancelled(cancel)) {
            return Status::kInvalid;
        }
        return Status::kOk;
    }
    if (is_cancelled(cancel)) {
        return Status::kInvalid;
    }
    out.transformable = true;
    out.segments = std::move(segments);
    return Status::kOk;
} catch (const std::bad_alloc&) {
    out = {};
    return Status::kOutOfMemory;
} catch (const std::length_error&) {
    out = {};
    return Status::kOutOfMemory;
}

Status transform_png_segment(std::span<const std::byte> source,
                             std::span<const std::byte> context_bytes,
                             std::vector<std::byte>& transformed) noexcept try {
    SegmentContext context;
    const Status parsed = parse_context(context_bytes, context);
    if (failed(parsed)) {
        return parsed;
    }
    if (source.size() != context.source_length) {
        return Status::kInvalid;
    }
    transformed.assign(source.begin(), source.end());
    const auto row_ops = group_row_ops(context);
    std::vector<std::byte> previous;
    std::vector<std::byte> filtered;
    std::vector<std::byte> raw;
    std::vector<std::byte> permuted;
    std::uint8_t previous_pass = 0xFF;
    std::uint32_t previous_pass_row = 0;
    for (std::size_t row_index = 0; row_index < context.rows.size(); ++row_index) {
        const RowRecord& row = context.rows[row_index];
        const std::size_t row_size = static_cast<std::size_t>(row.row_bytes) + 1;
        filtered.assign(row_size, std::byte{0});
        raw.resize(row_size);
        for (const OutputOp* op : row_ops[row_index]) {
            std::copy_n(source.begin() + static_cast<std::ptrdiff_t>(op->output_offset),
                        static_cast<std::size_t>(op->length),
                        filtered.begin() + static_cast<std::ptrdiff_t>(op->row_offset));
        }
        if (std::to_integer<std::uint8_t>(filtered[0]) != row.filter) {
            return Status::kCorrupt;
        }
        if (row_index == 0) {
            if (row.pass_row == 0) {
                previous.assign(row.row_bytes, std::byte{0});
            } else {
                previous = context.checkpoint;
            }
        } else if (row.pass != previous_pass) {
            if (row.pass_row != 0) {
                return Status::kCorrupt;
            }
            previous.assign(row.row_bytes, std::byte{0});
        } else if (row.pass_row != previous_pass_row + 1) {
            return Status::kCorrupt;
        }
        if (!unfilter(filtered, previous, row.bpp, raw)) {
            return Status::kCorrupt;
        }
        std::span<const std::byte> row_representation(raw);
        if (context.schema_version == 2) {
            permuted.resize(row_size);
            if (!permute_rgb16_row(raw, permuted)) {
                return Status::kInvalid;
            }
            row_representation = permuted;
        }
        for (const OutputOp* op : row_ops[row_index]) {
            std::copy_n(row_representation.begin() +
                            static_cast<std::ptrdiff_t>(op->row_offset),
                        static_cast<std::size_t>(op->length),
                        transformed.begin() + static_cast<std::ptrdiff_t>(op->output_offset));
        }
        previous.assign(raw.begin() + 1, raw.end());
        previous_pass = row.pass;
        previous_pass_row = row.pass_row;
    }
    return Status::kOk;
} catch (const std::bad_alloc&) {
    transformed.clear();
    return Status::kOutOfMemory;
} catch (const std::length_error&) {
    transformed.clear();
    return Status::kOutOfMemory;
}

Status restore_png_segment(std::span<const std::byte> transformed,
                           std::span<const std::byte> context_bytes,
                           std::vector<std::byte>& source) noexcept try {
    SegmentContext context;
    const Status parsed = parse_context(context_bytes, context);
    if (failed(parsed)) {
        return parsed;
    }
    if (transformed.size() != context.source_length) {
        return Status::kInvalid;
    }
    source.assign(transformed.size(), std::byte{0});
    const auto row_ops = group_row_ops(context);
    for (const OutputOp& op : context.ops) {
        if (op.kind == 0) {
            std::copy_n(transformed.begin() + static_cast<std::ptrdiff_t>(op.output_offset),
                        static_cast<std::size_t>(op.length),
                        source.begin() + static_cast<std::ptrdiff_t>(op.output_offset));
        }
    }

    std::vector<std::byte> previous;
    std::vector<std::byte> raw;
    std::vector<std::byte> filtered;
    std::vector<std::byte> interleaved;
    std::uint8_t previous_pass = 0xFF;
    std::uint32_t previous_pass_row = 0;
    for (std::size_t row_index = 0; row_index < context.rows.size(); ++row_index) {
        const RowRecord& row = context.rows[row_index];
        const std::size_t row_size = static_cast<std::size_t>(row.row_bytes) + 1;
        raw.assign(row_size, std::byte{0});
        filtered.resize(row_size);
        for (const OutputOp* op : row_ops[row_index]) {
            std::copy_n(transformed.begin() + static_cast<std::ptrdiff_t>(op->output_offset),
                        static_cast<std::size_t>(op->length),
                        raw.begin() + static_cast<std::ptrdiff_t>(op->row_offset));
        }
        if (context.schema_version == 2) {
            interleaved.resize(row_size);
            if (!inverse_permute_rgb16_row(raw, interleaved)) {
                return Status::kInvalid;
            }
            raw.swap(interleaved);
        }
        if (std::to_integer<std::uint8_t>(raw[0]) != row.filter) {
            return Status::kCorrupt;
        }
        if (row_index == 0) {
            if (row.pass_row == 0) {
                previous.assign(row.row_bytes, std::byte{0});
            } else {
                previous = context.checkpoint;
            }
        } else if (row.pass != previous_pass) {
            if (row.pass_row != 0) {
                return Status::kCorrupt;
            }
            previous.assign(row.row_bytes, std::byte{0});
        } else if (row.pass_row != previous_pass_row + 1) {
            return Status::kCorrupt;
        }
        filter_row(raw, previous, row.bpp, filtered);
        for (const OutputOp* op : row_ops[row_index]) {
            std::copy_n(filtered.begin() + static_cast<std::ptrdiff_t>(op->row_offset),
                        static_cast<std::size_t>(op->length),
                        source.begin() + static_cast<std::ptrdiff_t>(op->output_offset));
        }
        previous.assign(raw.begin() + 1, raw.end());
        previous_pass = row.pass;
        previous_pass_row = row.pass_row;
    }
    return Status::kOk;
} catch (const std::bad_alloc&) {
    source.clear();
    return Status::kOutOfMemory;
} catch (const std::length_error&) {
    source.clear();
    return Status::kOutOfMemory;
}

Status validate_png_segment_context(std::span<const std::byte> context_bytes) noexcept try {
    SegmentContext context;
    return parse_context(context_bytes, context);
} catch (const std::bad_alloc&) {
    return Status::kOutOfMemory;
} catch (const std::length_error&) {
    return Status::kOutOfMemory;
}

}  // namespace digamma::codec::media::detail
