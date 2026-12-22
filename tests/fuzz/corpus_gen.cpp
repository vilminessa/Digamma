// Seed corpus generator for the fuzz harnesses.
//
//   dgm_fuzz_corpus [output-root]        (default: ./corpus)
//
// The corpus is generated from real encoder output instead of being committed:
// every file is a valid artifact for its target (an empty .v6 archive, a DGLZ
// payload, the LZ token streams of vectors A-G, a rANS descriptor+frame, ...),
// so a fresh checkout gets meaningful seeds without binary blobs in git.
//
// The CMake build runs this into <build>/tests/fuzz/corpus (see
// tests/fuzz/CMakeLists.txt); pass tests/fuzz/corpus to keep the seeds next to
// the sources instead (that path is gitignored).

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "digamma/codec/dglz/dglz.hpp"
#include "digamma/codec/dglz2/dglz2.hpp"
#include "digamma/codec/media/media.hpp"
#include "digamma/codec/detail/lz/encoder.hpp"
#include "digamma/codec/detail/lz/header.hpp"
#include "digamma/codec/detail/lz/streams.hpp"
#include "digamma/codec/rans/codec.hpp"
#include "digamma/codec/rans/common.hpp"
#include "digamma/codec/detail/rans/model.hpp"
#include "digamma/codec/detail/rans/serialize.hpp"
#include "digamma/format/errors.hpp"
#include "digamma/format/toc.hpp"
#include "digamma/format/writer.hpp"
#include "fuzz_inputs.hpp"

namespace fs = std::filesystem;

namespace {

// ---------------------------------------------------------------------------
// Small deterministic data builders (mirrors of the unit test corpora).
// ---------------------------------------------------------------------------

std::vector<std::byte> bytes_from(std::string_view text) {
    std::vector<std::byte> out;
    out.reserve(text.size());
    for (const char character : text) {
        out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(character)));
    }
    return out;
}

std::vector<std::byte> random_bytes(std::size_t count, std::uint32_t seed) {
    std::vector<std::byte> out;
    out.reserve(count);
    std::uint32_t state = seed;
    for (std::size_t index = 0; index < count; ++index) {
        state = state * 1664525u + 1013904223u;
        out.push_back(static_cast<std::byte>(state >> 24));
    }
    return out;
}

std::vector<std::byte> text_bytes(std::size_t count) {
    const std::string unit = "the quick brown fox jumps over the lazy dog. ";
    std::string text;
    text.reserve(count + unit.size());
    while (text.size() < count) {
        text.append(unit);
    }
    text.resize(count);
    return bytes_from(text);
}

std::vector<std::byte> pattern_bytes(std::size_t count) {
    const std::string unit = "0123456789abcdef";
    std::vector<std::byte> out;
    out.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(unit[index % unit.size()])));
    }
    return out;
}

std::vector<std::byte> bytes_of(std::span<const std::uint8_t> data) {
    std::vector<std::byte> out;
    out.reserve(data.size());
    for (const std::uint8_t value : data) {
        out.push_back(static_cast<std::byte>(value));
    }
    return out;
}

// ---------------------------------------------------------------------------
// Output helpers.
// ---------------------------------------------------------------------------

void write_file(const fs::path& path, std::span<const std::byte> data) {
    fs::create_directories(path.parent_path());
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream) {
        std::fprintf(stderr, "cannot write %s\n", path.string().c_str());
        std::exit(1);
    }
    if (!data.empty()) {
        stream.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    }
}

// The DGLZ harness reads expected_size from the first four bytes.
void write_size_prefixed(const fs::path& path, std::span<const std::byte> payload, std::uint32_t expected_size) {
    std::vector<std::byte> data;
    data.reserve(4 + payload.size());
    for (int index = 0; index < 4; ++index) {
        data.push_back(static_cast<std::byte>((expected_size >> (8 * index)) & 0xFFu));
    }
    data.insert(data.end(), payload.begin(), payload.end());
    write_file(path, data);
}

// ---------------------------------------------------------------------------
// Per-target seeds.
// ---------------------------------------------------------------------------

void write_format_seeds(const fs::path& root) {
    using namespace digamma::format;
    const fs::path dir = root / "format_reader";

    const std::vector<std::byte> empty = build_empty_archive();
    write_file(dir / "empty.v6", empty);
    write_file(dir / "truncated.v6", std::span<const std::byte>(empty).first(empty.size() / 2));

    std::vector<std::byte> corrupt = empty;
    corrupt.back() = static_cast<std::byte>(std::to_integer<std::uint8_t>(corrupt.back()) ^ 0xFFu);
    write_file(dir / "footer_corrupt.v6", corrupt);

    std::vector<std::byte> trailing = empty;
    for (const int value : {0xDE, 0xAD, 0xBE, 0xEF}) {
        trailing.push_back(static_cast<std::byte>(value));
    }
    write_file(dir / "trailing.v6", trailing);

    // One directory entry exercises the TOC decoder beyond the empty archive.
    Toc toc;
    TocEntry entry;
    entry.type = EntryType::kDir;
    entry.name = bytes_from("dir");
    toc.entries.push_back(entry);
    const Result<std::vector<std::byte>> archive = build_archive_no_blocks(toc);
    if (archive.ok()) {
        write_file(dir / "one_dir.v6", archive.value());
    }
}

void write_dglz_seeds(const fs::path& root) {
    using namespace digamma::codec;
    const fs::path dir = root / "dglz_decompress";

    std::vector<std::pair<std::string, std::vector<std::byte>>> inputs;
    inputs.emplace_back("single_byte", std::vector<std::byte>{std::byte{0x5A}});
    inputs.emplace_back("text_5000", text_bytes(5000));
    inputs.emplace_back("random_64k", random_bytes(64 * 1024, 0xC0FFEEu));
    inputs.emplace_back("pattern_64k", pattern_bytes(64 * 1024));
    inputs.emplace_back("a_64k", std::vector<std::byte>(64 * 1024, std::byte{0x61}));

    for (const auto& [name, data] : inputs) {
        const dglz::Result compressed = dglz::compress(data);
        if (!compressed.ok()) {
            continue;
        }
        const auto expected = static_cast<std::uint32_t>(data.size());
        write_size_prefixed(dir / name, compressed.bytes, expected);
        // Same payload with the tail cut off: the size field no longer matches.
        if (compressed.bytes.size() > 8) {
            write_size_prefixed(dir / (name + "_truncated"),
                                std::span<const std::byte>(compressed.bytes).first(compressed.bytes.size() - 8),
                                expected);
        }
    }
}

// The DGLZ2 harness reads a codec parameter block, then expected_size, then
// the payload.
void write_dglz2_seeds(const fs::path& root) {
    using namespace digamma::codec;
    const fs::path dir = root / "dglz2_decode";

    const dglz2::Config config;
    const dglz2::CodecParams params = dglz2::params_of(config);
    std::vector<std::byte> preamble;
    if (dglz2::encode_params(params, preamble) != dglz2::Status::kOk) {
        return;
    }

    std::vector<std::pair<std::string, std::vector<std::byte>>> inputs;
    inputs.emplace_back("single_byte", std::vector<std::byte>{std::byte{0x5A}});
    inputs.emplace_back("text_5000", text_bytes(5000));
    inputs.emplace_back("random_64k", random_bytes(64 * 1024, 0xC0FFEEu));
    inputs.emplace_back("pattern_64k", pattern_bytes(64 * 1024));
    inputs.emplace_back("a_64k", std::vector<std::byte>(64 * 1024, std::byte{0x61}));

    for (const auto& [name, data] : inputs) {
        const dglz2::Result compressed = dglz2::compress(data, config);
        if (!compressed.ok()) {
            continue;
        }
        std::vector<std::byte> seed = preamble;
        const auto expected = static_cast<std::uint32_t>(data.size());
        for (int index = 0; index < 4; ++index) {
            seed.push_back(static_cast<std::byte>((expected >> (8 * index)) & 0xFFu));
        }
        seed.insert(seed.end(), compressed.bytes.begin(), compressed.bytes.end());
        write_file(dir / name, seed);
        // Same payload with the tail cut off: the size field no longer matches.
        if (compressed.bytes.size() > 8) {
            std::vector<std::byte> truncated = seed;
            truncated.resize(truncated.size() - 8);
            write_file(dir / (name + "_truncated"), truncated);
        }
    }
}

// The media harness reads a u32 expected_size, then the payload
// (docs/MEDIA.md).
void write_media_seeds(const fs::path& root) {
    using namespace digamma::codec;
    const fs::path dir = root / "media_payload";

    const media::Config config;
    std::vector<std::pair<std::string, std::vector<std::byte>>> inputs;
    inputs.emplace_back("empty", std::vector<std::byte>{});
    inputs.emplace_back("single_byte", std::vector<std::byte>{std::byte{0x5A}});
    inputs.emplace_back("text_5000", text_bytes(5000));
    inputs.emplace_back("random_64k", random_bytes(64 * 1024, 0xC0FFEEu));
    inputs.emplace_back("pattern_64k", pattern_bytes(64 * 1024));
    inputs.emplace_back("a_64k", std::vector<std::byte>(64 * 1024, std::byte{0x61}));

    for (const auto& [name, data] : inputs) {
        const media::Result compressed = media::compress(data, config);
        if (!compressed.ok()) {
            continue;
        }
        std::vector<std::byte> seed;
        const auto expected = static_cast<std::uint32_t>(data.size());
        for (int index = 0; index < 4; ++index) {
            seed.push_back(static_cast<std::byte>((expected >> (8 * index)) & 0xFFu));
        }
        seed.insert(seed.end(), compressed.bytes.begin(), compressed.bytes.end());
        write_file(dir / name, seed);
        // Same payload with the tail cut off: the envelope no longer adds up.
        if (compressed.bytes.size() > 8) {
            std::vector<std::byte> truncated = seed;
            truncated.resize(truncated.size() - 8);
            write_file(dir / (name + "_truncated"), truncated);
        }
    }
}

void write_lz_seeds(const fs::path& root) {
    using namespace digamma::codec;
    const fs::path dir = root / "lz_decode";

    std::vector<std::pair<std::string, std::vector<std::byte>>> inputs;
    inputs.emplace_back("vector_a_repeated_byte", bytes_from(std::string(16, 'a')));
    inputs.emplace_back("vector_b_period_three", bytes_from("abcabcabcabc"));
    inputs.emplace_back("vector_c_abracadabra", bytes_from("abracadabra"));
    inputs.emplace_back("vector_d_adjacent_matches", bytes_from("abcdefghabcdabcd"));
    inputs.emplace_back("vector_e_long_match", bytes_from(std::string(1024, 'a')));
    inputs.emplace_back("vector_f_all_literals", random_bytes(300, 0x12345678u));
    inputs.emplace_back("vector_g_empty", std::vector<std::byte>{});
    inputs.emplace_back("text_4096", text_bytes(4096));

    for (const auto& [name, data] : inputs) {
        const lz::Config config = lz::fast_config();
        const lz::LzStreams streams = lz::encode(data, config);
        lz::LzHeader header = lz::make_header(data.size(), config);
        std::uint8_t mask = 0;
        for (std::size_t index = 0; index < lz::kStreamCount; ++index) {
            if (!streams.data[index].empty()) {
                mask = static_cast<std::uint8_t>(mask | (1u << index));
            }
        }
        header.stream_mask = mask;
        write_file(dir / name, fuzz::make_lz_input(streams, header));
    }
}

// Descriptor + frame that the rANS harness decodes in one go.
std::vector<std::byte> make_rans_input(std::span<const std::byte> symbols, std::uint32_t lanes) {
    using namespace digamma::codec::rans;
    std::array<std::uint64_t, kSymbols> histogram{};
    for (const std::byte value : symbols) {
        ++histogram[std::to_integer<std::size_t>(value)];
    }
    FrequencyTable table;
    if (normalize(histogram, static_cast<std::uint64_t>(symbols.size()), kScale, table.freq) != Status::kOk) {
        return {};
    }
    build_cum(table.freq, table.cum);

    EncoderOutput encoded;
    if (encode(symbols, table, kDefaultParams, lanes, encoded) != Status::kOk) {
        return {};
    }

    Descriptor descriptor;
    descriptor.lanes = static_cast<std::uint8_t>(lanes);
    descriptor.table = table;
    std::vector<std::byte> out;
    if (write_descriptor(descriptor, out) != Status::kOk) {
        return {};
    }
    std::vector<std::byte> frame;
    if (write_frame(encoded, static_cast<std::uint32_t>(symbols.size()), frame) != Status::kOk) {
        return {};
    }
    out.insert(out.end(), frame.begin(), frame.end());
    return out;
}

void write_rans_seeds(const fs::path& root) {
    const fs::path dir = root / "rans_frame";

    std::vector<std::pair<std::string, std::vector<std::byte>>> inputs;
    inputs.emplace_back("text_1000", text_bytes(1000));
    inputs.emplace_back("single_symbol", std::vector<std::byte>(64, std::byte{0x42}));
    inputs.emplace_back("random_512", random_bytes(512, 0x5EEDu));
    for (const auto& [name, data] : inputs) {
        const std::vector<std::byte> input = make_rans_input(data, 8);
        if (!input.empty()) {
            write_file(dir / name, input);
        }
    }
    // No descriptor: the harness falls back to the input histogram.
    write_file(dir / "no_descriptor", random_bytes(256, 0xBADu));
}

void write_uleb128_seeds(const fs::path& root) {
    const fs::path dir = root / "uleb128";
    const std::vector<std::vector<std::uint8_t>> values = {
        {0x00},
        {0x01},
        {0x7F},
        {0x80, 0x01},
        {0xAC, 0x02},
        {0xFF, 0xFF, 0x03},
        {0xFF, 0x7F},
        {0x80, 0x80, 0x80, 0x80, 0x00},
        {0xFF, 0xFF, 0xFF, 0xFF, 0x0F},                                // u32 max
        {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01},  // 10-byte u64
        {0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80},  // overlong
        {0x01, 0x02, 0x03, 0x7F, 0x80, 0x01},
    };
    int index = 0;
    for (const std::vector<std::uint8_t>& value : values) {
        write_file(dir / ("varint_" + std::to_string(index++)), bytes_of(value));
    }
}

void write_lz_header_seeds(const fs::path& root) {    using namespace digamma::codec::lz;
    const fs::path dir = root / "lz_header";

    LzHeader base;
    base.uncompressed_size = 1000;
    base.segment_shift = 16;
    base.num_segments = num_segments(base.uncompressed_size, base.segment_shift);
    base.stream_mask = kAllStreamsMask;
    base.window_block = true;

    std::vector<LzHeader> headers;
    headers.push_back(base);
    LzHeader single_segment = base;
    single_segment.segment_shift = 0;
    single_segment.num_segments = num_segments(single_segment.uncompressed_size, single_segment.segment_shift);
    headers.push_back(single_segment);
    LzHeader per_segment = base;
    per_segment.table_per_segment = true;
    headers.push_back(per_segment);
    LzHeader sparse = base;
    sparse.stream_mask = 0x05;
    headers.push_back(sparse);
    LzHeader empty_block;
    empty_block.uncompressed_size = 0;
    empty_block.num_segments = 1;
    headers.push_back(empty_block);

    int index = 0;
    for (const LzHeader& header : headers) {
        write_file(dir / ("header_" + std::to_string(index++)), encode_header(header));
    }

    std::vector<std::byte> bad_version = encode_header(base);
    bad_version[0] = std::byte{2};
    write_file(dir / "bad_version", bad_version);

    std::vector<std::byte> bad_reserved = encode_header(base);
    bad_reserved[2] = std::byte{1};
    write_file(dir / "bad_reserved", bad_reserved);
}

// Concatenated payloads of one codec, plus truncated, retry-path and
// tight-limit copies. Layout of the harness input: u8 control, u32 limit word,
// then the stream bytes (see fuzz_stream.cpp).
void write_stream_seeds(const fs::path& root) {
    using namespace digamma::codec;
    const fs::path dir = root / "stream";
    const std::vector<std::byte> data = text_bytes(3000);

    const auto seed = [](std::uint8_t control, std::span<const std::byte> payload,
                         std::uint32_t limit_word = 0) {
        std::vector<std::byte> out{static_cast<std::byte>(control)};
        for (int index = 0; index < 4; ++index) {
            out.push_back(static_cast<std::byte>((limit_word >> (8 * index)) & 0xFFu));
        }
        out.insert(out.end(), payload.begin(), payload.end());
        return out;
    };

    const dglz::Result v1 = dglz::compress(data);
    if (v1.ok()) {
        std::vector<std::byte> two = v1.bytes;
        two.insert(two.end(), v1.bytes.begin(), v1.bytes.end());
        write_file(dir / "v1_two_blocks", seed(0x00, two));        // chunk 1
        write_file(dir / "v1_chunk3", seed(0x02, v1.bytes));       // chunk 3
        write_file(dir / "v1_chunk17", seed(0x04, v1.bytes));      // chunk 17
        write_file(dir / "v1_chunk4096", seed(0x06, v1.bytes));    // chunk 4096
        write_file(dir / "v1_retry", seed(0x08, v1.bytes));        // short output buffer first
        write_file(dir / "v1_tight_limits", seed(0x10, v1.bytes, 0x800));  // limits from the word
        write_file(dir / "v1_compress", seed(0x40, text_bytes(512), 0x100));  // compress round trip
        write_file(dir / "v1_truncated",
                   seed(0x00, std::span<const std::byte>(v1.bytes).first(v1.bytes.size() - 7)));
    }
    const dglz2::Result v2 = dglz2::compress(data);
    if (v2.ok()) {
        std::vector<std::byte> two = v2.bytes;
        two.insert(two.end(), v2.bytes.begin(), v2.bytes.end());
        write_file(dir / "v2_two_blocks", seed(0x01, two));       // chunk 1
        write_file(dir / "v2_retry", seed(0x09, v2.bytes));       // short output buffer first
        write_file(dir / "v2_truncated",
                   seed(0x01, std::span<const std::byte>(v2.bytes).first(v2.bytes.size() - 5)));
    }
    // A declared STORE block.
    write_file(dir / "store_block", seed(0x60, text_bytes(64)));
    // A batch of three blocks (mode 4: the harness splits the payload).
    if (v1.ok() && v2.ok()) {
        std::vector<std::byte> batch = v1.bytes;
        batch.insert(batch.end(), v2.bytes.begin(), v2.bytes.end());
        const std::vector<std::byte> tail = text_bytes(64);
        batch.insert(batch.end(), tail.begin(), tail.end());
        write_file(dir / "batch_mixed", seed(0x80, batch));
    }
}

}  // namespace

int main(int argc, char** argv) {
    const fs::path root = argc > 1 ? fs::path(argv[1]) : fs::path("corpus");
    write_format_seeds(root);
    write_dglz_seeds(root);
    write_dglz2_seeds(root);
    write_media_seeds(root);
    write_lz_seeds(root);
    write_rans_seeds(root);
    write_uleb128_seeds(root);
    write_lz_header_seeds(root);
    write_stream_seeds(root);
    std::printf("fuzz seed corpus written to %s\n", root.string().c_str());
    return 0;
}
