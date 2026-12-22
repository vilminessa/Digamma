// Sparse/dense frequency-table serialisation (params v3): the bitmap layout,
// the canonical size boundary, and every rejection rule of the reader.

#include <cstddef>
#include <cstdint>
#include <vector>

#include "dglz2_test_support.hpp"
#include "digamma/codec/detail/rans/model.hpp"
#include "digamma/codec/rans/common.hpp"
#include "tables.hpp"

namespace {

using digamma::codec::dglz2::append_table;
using digamma::codec::dglz2::kDenseTableBytes;
using digamma::codec::dglz2::kSymbolBitmapBytes;
using digamma::codec::dglz2::read_table;
using digamma::codec::dglz2::Status;
using digamma::codec::dglz2::table_size;
using digamma::codec::rans::FrequencyTable;
using digamma::codec::rans::kScale;
using digamma::codec::rans::kSymbols;

// A table with `count` present symbols (0..count-1) summing exactly to M.
FrequencyTable make_table(std::size_t count) {
    FrequencyTable table;
    const std::uint32_t base = kScale / static_cast<std::uint32_t>(count);
    for (std::size_t symbol = 0; symbol < count; ++symbol) {
        table.freq[symbol] = static_cast<std::uint16_t>(base);
    }
    table.freq[0] = static_cast<std::uint16_t>(kScale - base * (count - 1));
    digamma::codec::rans::build_cum(table.freq, table.cum);
    return table;
}

std::vector<std::byte> encode(const FrequencyTable& table, bool sparse) {
    std::vector<std::byte> out;
    append_table(table, sparse, out);
    return out;
}

Status read(const std::vector<std::byte>& bytes, bool sparse, FrequencyTable& table,
            std::size_t* cursor_out = nullptr) {
    std::size_t cursor = 0;
    const Status status = read_table(bytes, cursor, sparse, table);
    if (cursor_out != nullptr) {
        *cursor_out = cursor;
    }
    return status;
}

}  // namespace

TEST(sparse_single_symbol_roundtrip) {
    const FrequencyTable table = make_table(1);
    REQUIRE_EQ(table_size(table, true), kSymbolBitmapBytes + 2);
    REQUIRE_EQ(table_size(table, false), kDenseTableBytes);

    const std::vector<std::byte> bytes = encode(table, true);
    REQUIRE_EQ(bytes.size(), kSymbolBitmapBytes + 2);
    FrequencyTable parsed;
    std::size_t cursor = 0;
    REQUIRE_EQ(read(bytes, true, parsed, &cursor), Status::kOk);
    REQUIRE_EQ(cursor, bytes.size());
    REQUIRE(parsed.freq == table.freq);
}

TEST(sparse_canonical_boundary_is_k239) {
    // The encoder's canonical rule: sparse iff 32 + 2K < 512.
    REQUIRE(table_size(make_table(239), true) < table_size(make_table(239), false));
    REQUIRE(table_size(make_table(240), true) == table_size(make_table(240), false));
    REQUIRE(table_size(make_table(240), true) == 512);
}

TEST(sparse_full_table_is_accepted) {
    // The decoder does not enforce the canonical form: K = 256 is legal.
    const FrequencyTable table = make_table(256);
    REQUIRE_EQ(table_size(table, true), kSymbolBitmapBytes + 2 * kSymbols);
    const std::vector<std::byte> bytes = encode(table, true);
    FrequencyTable parsed;
    REQUIRE_EQ(read(bytes, true, parsed), Status::kOk);
    REQUIRE(parsed.freq == table.freq);
}

TEST(sparse_zero_table_is_invalid) {
    const std::vector<std::byte> bytes(kSymbolBitmapBytes, std::byte{0});
    FrequencyTable parsed;
    REQUIRE_EQ(read(bytes, true, parsed), Status::kInvalid);
}

TEST(sparse_sum_mismatch_is_invalid) {
    const FrequencyTable table = make_table(4);
    std::vector<std::byte> bytes = encode(table, true);
    bytes.back() = static_cast<std::byte>(std::to_integer<std::uint8_t>(bytes.back()) + 1);
    FrequencyTable parsed;
    REQUIRE_EQ(read(bytes, true, parsed), Status::kInvalid);
}

TEST(sparse_present_symbol_with_zero_frequency_is_invalid) {
    std::vector<std::byte> bytes(kSymbolBitmapBytes, std::byte{0});
    bytes[0] = std::byte{0x01};  // symbol 0 present ...
    bytes.push_back(std::byte{0x00});
    bytes.push_back(std::byte{0x00});  // ... with frequency 0
    FrequencyTable parsed;
    REQUIRE_EQ(read(bytes, true, parsed), Status::kInvalid);
}

TEST(sparse_truncated_inputs) {
    FrequencyTable parsed;
    REQUIRE_EQ(read({}, true, parsed), Status::kTruncated);

    // Bitmap cut short.
    const FrequencyTable table = make_table(3);
    std::vector<std::byte> bytes = encode(table, true);
    bytes.resize(kSymbolBitmapBytes - 1);
    REQUIRE_EQ(read(bytes, true, parsed), Status::kTruncated);

    // Frequencies cut short: the bitmap announces 3 symbols, 5 of the 6 bytes.
    bytes = encode(table, true);
    bytes.resize(kSymbolBitmapBytes + 5);
    REQUIRE_EQ(read(bytes, true, parsed), Status::kTruncated);
}

TEST(dense_roundtrip_and_rejections) {
    const FrequencyTable table = make_table(7);
    const std::vector<std::byte> bytes = encode(table, false);
    REQUIRE_EQ(bytes.size(), kDenseTableBytes);
    FrequencyTable parsed;
    std::size_t cursor = 0;
    REQUIRE_EQ(read(bytes, false, parsed, &cursor), Status::kOk);
    REQUIRE_EQ(cursor, kDenseTableBytes);
    REQUIRE(parsed.freq == table.freq);

    REQUIRE_EQ(read({}, false, parsed), Status::kTruncated);
    std::vector<std::byte> truncated = bytes;
    truncated.pop_back();
    REQUIRE_EQ(read(truncated, false, parsed), Status::kTruncated);

    std::vector<std::byte> bad_sum = bytes;
    bad_sum[0] = static_cast<std::byte>(std::to_integer<std::uint8_t>(bad_sum[0]) + 1);
    REQUIRE_EQ(read(bad_sum, false, parsed), Status::kInvalid);
}

TEST(sparse_and_dense_carry_the_same_model) {
    const FrequencyTable table = make_table(11);
    FrequencyTable from_sparse;
    FrequencyTable from_dense;
    REQUIRE_EQ(read(encode(table, true), true, from_sparse), Status::kOk);
    REQUIRE_EQ(read(encode(table, false), false, from_dense), Status::kOk);
    REQUIRE(from_sparse.freq == from_dense.freq);
    REQUIRE(from_sparse.freq == table.freq);
}
