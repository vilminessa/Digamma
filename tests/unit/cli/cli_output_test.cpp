#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "output.hpp"
#include "test.hpp"

using digamma::cli::Align;
using digamma::cli::JsonWriter;

namespace {

std::vector<std::string> split(std::string_view text, char separator) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (true) {
        const std::size_t position = text.find(separator, start);
        if (position == std::string_view::npos) {
            parts.emplace_back(text.substr(start));
            return parts;
        }
        parts.emplace_back(text.substr(start, position - start));
        start = position + 1;
    }
}

}  // namespace

// --- JSON writer ------------------------------------------------------------

TEST(json_writer_escapes_strings) {
    JsonWriter writer;
    writer.value("quote \" backslash \\ newline \n tab \t control \x01 end");
    REQUIRE_EQ(writer.str(),
               std::string("\"quote \\\" backslash \\\\ newline \\u000a tab \\u0009 control \\u0001 end\""));
}

TEST(json_writer_passes_utf8) {
    JsonWriter writer;
    writer.value("привет");
    REQUIRE_EQ(writer.str(), std::string("\"привет\""));
}

TEST(json_escape_replaces_invalid_utf8) {
    using digamma::cli::json_escape;
    const std::string replacement = "\xEF\xBF\xBD";  // U+FFFD

    // Valid text (including 2, 3 and 4 byte sequences) is passed through.
    REQUIRE_EQ(json_escape("a"), std::string("a"));
    REQUIRE_EQ(json_escape("é"), std::string("é"));
    REQUIRE_EQ(json_escape("привет"), std::string("привет"));
    REQUIRE_EQ(json_escape("\xF0\x9F\x98\x80"), std::string("\xF0\x9F\x98\x80"));  // U+1F600

    // A lone continuation byte, a truncated sequence and a bad lead byte.
    REQUIRE_EQ(json_escape("\x80"), replacement);
    REQUIRE_EQ(json_escape("a\xE2\x82"), std::string("a") + replacement);
    REQUIRE_EQ(json_escape("\xFF"), replacement);

    // Overlong, surrogate and out-of-range encodings are replaced too.
    REQUIRE_EQ(json_escape("\xC0\xAF"), replacement);         // overlong '/'
    REQUIRE_EQ(json_escape("\xED\xA0\x80"), replacement);     // U+D800
    REQUIRE_EQ(json_escape("\xF4\x90\x80\x80"), replacement); // > U+10FFFF

    // The control-character and quote escapes still apply around raw bytes.
    REQUIRE_EQ(json_escape("\"\\\x01\x80"), std::string("\\\"\\\\\\u0001") + replacement);
}

TEST(json_writer_nested_object) {
    JsonWriter writer;
    writer.begin_object();
    writer.key("schema").value("dgm.list/1");
    writer.key("files").begin_array().value("a.v6").value("b.txt").end_array();
    writer.key("count").value(2);
    writer.key("ok").value(true);
    writer.key("missing").null_value();
    writer.end_object();
    REQUIRE_EQ(writer.str(),
               std::string("{\"schema\":\"dgm.list/1\",\"files\":[\"a.v6\",\"b.txt\"],"
                           "\"count\":2,\"ok\":true,\"missing\":null}"));
}

TEST(json_writer_array_of_objects) {
    JsonWriter writer;
    writer.begin_array();
    writer.begin_object().key("n").value(1).end_object();
    writer.begin_object().key("n").value(2).end_object();
    writer.end_array();
    REQUIRE_EQ(writer.str(), std::string("[{\"n\":1},{\"n\":2}]"));
}

TEST(json_writer_empty_containers) {
    JsonWriter object;
    object.begin_object().end_object();
    REQUIRE_EQ(object.str(), std::string("{}"));

    JsonWriter array;
    array.begin_array().end_array();
    REQUIRE_EQ(array.str(), std::string("[]"));
}

TEST(json_schema_id) {
    REQUIRE_EQ(digamma::cli::schema_id("add"), std::string("dgm.add/1"));
    REQUIRE_EQ(digamma::cli::schema_id("error"), std::string("dgm.error/1"));
    REQUIRE_EQ(digamma::cli::schema_id("progress"), std::string("dgm.progress/1"));
}

TEST(error_and_warning_format) {
    REQUIRE_EQ(digamma::cli::format_error("boom"), std::string("dgm: error: boom"));
    REQUIRE_EQ(digamma::cli::format_warning("careful"), std::string("dgm: warning: careful"));
}

// --- code points and columns ------------------------------------------------

TEST(utf8_code_point_count) {
    REQUIRE_EQ(digamma::cli::utf8_code_point_count(""), std::size_t{0});
    REQUIRE_EQ(digamma::cli::utf8_code_point_count("abc"), std::size_t{3});
    REQUIRE_EQ(digamma::cli::utf8_code_point_count("привет"), std::size_t{6});
    REQUIRE_EQ(digamma::cli::utf8_code_point_count("aя"), std::size_t{2});
}

TEST(listing_column_spec) {
    const auto& columns = digamma::cli::listing_columns();
    REQUIRE_EQ(columns.size(), std::size_t{6});
    const char* const expected[] = {"Date", "Time", "Attr", "Size", "Compressed", "Name"};
    for (std::size_t index = 0; index < columns.size(); ++index) {
        REQUIRE_EQ(columns[index].header, std::string_view(expected[index]));
        REQUIRE(columns[index].formatter != nullptr);
    }
    REQUIRE_EQ(columns[3].align, Align::kRight);
    REQUIRE_EQ(columns[4].align, Align::kRight);
    REQUIRE_EQ(columns[0].align, Align::kLeft);
    REQUIRE_EQ(columns[5].align, Align::kLeft);
}

TEST(format_timestamp) {
    REQUIRE_EQ(digamma::cli::format_timestamp(0), std::string("1970-01-01 00:00:00"));
    REQUIRE_EQ(digamma::cli::format_timestamp(1'000'000'000), std::string("1970-01-01 00:00:01"));
    REQUIRE_EQ(digamma::cli::format_timestamp(-1), std::string("1969-12-31 23:59:59"));
    REQUIRE_EQ(digamma::cli::format_timestamp(1'767'323'045'000'000'000),
               std::string("2026-01-02 03:04:05"));
}

TEST(format_attr) {
    REQUIRE_EQ(digamma::cli::format_attr(0040000, 0), std::string("D...."));
    REQUIRE_EQ(digamma::cli::format_attr(0, 0x20), std::string("....A"));
    REQUIRE_EQ(digamma::cli::format_attr(0100644, 0x21), std::string(".R..A"));
    REQUIRE_EQ(digamma::cli::format_attr(0, 0x10), std::string("D...."));
    REQUIRE_EQ(digamma::cli::format_attr(0, 0x07), std::string(".RHS."));
}

TEST(format_bytes) {
    REQUIRE_EQ(digamma::cli::format_bytes(0), std::string("0 B"));
    REQUIRE_EQ(digamma::cli::format_bytes(512), std::string("512 B"));
    REQUIRE_EQ(digamma::cli::format_bytes(1024), std::string("1.0 KiB"));
    REQUIRE_EQ(digamma::cli::format_bytes(1536), std::string("1.5 KiB"));
    REQUIRE_EQ(digamma::cli::format_bytes(1024 * 1024), std::string("1.0 MiB"));
}

TEST(listing_table_aligns_by_code_point) {
    const std::string table = digamma::cli::format_listing_table(
        {{"датадата", "12:00:00", "A", "1", "1", "файл.txt"}},
        {"", "", "", "1", "1", "1 файл"});
    const std::vector<std::string> lines = split(table, '\n');
    REQUIRE_EQ(lines.size(), std::size_t{4});

    // Date is 8 code points wide in both the header and the Cyrillic row, so
    // the Time column starts at the same code point offset in both lines.
    const std::size_t header_time = lines[0].find("Time");
    const std::size_t row_time = lines[1].find("12:00:00");
    REQUIRE(header_time != std::string::npos);
    REQUIRE(row_time != std::string::npos);
    REQUIRE_EQ(digamma::cli::utf8_code_point_count(std::string_view(lines[0]).substr(0, header_time)),
               digamma::cli::utf8_code_point_count(std::string_view(lines[1]).substr(0, row_time)));

    REQUIRE_EQ(lines[0].substr(0, 4), std::string("Date"));
    REQUIRE(lines[1].find("файл.txt") != std::string::npos);
    REQUIRE(lines[2].find("---") != std::string::npos);
    REQUIRE(lines[3].find("1 файл") != std::string::npos);
}

TEST(listing_table_right_aligns_sizes) {
    const std::string table = digamma::cli::format_listing_table(
        {{"2026-01-02", "12:00:00", "A", "1234", "1", "file.txt"}},
        {"", "", "", "99", "1", "1 file"});
    const std::vector<std::string> lines = split(table, '\n');
    REQUIRE_EQ(lines.size(), std::size_t{4});

    const std::size_t row_size = lines[1].find("1234");
    const std::size_t total_size = lines[3].find("99");
    REQUIRE(row_size != std::string::npos);
    REQUIRE(total_size != std::string::npos);
    // Right aligned: both cells end at the same column.
    REQUIRE_EQ(row_size + 4, total_size + 2);
}

TEST(listing_table_without_rows) {
    const std::string table = digamma::cli::format_listing_table({});
    const std::vector<std::string> lines = split(table, '\n');
    REQUIRE_EQ(lines.size(), std::size_t{1});
    REQUIRE_EQ(lines[0].substr(0, 4), std::string("Date"));
}
