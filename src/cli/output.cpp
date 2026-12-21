#include "output.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iomanip>
#include <sstream>
#include <system_error>

namespace digamma::cli {
namespace {

constexpr char kHexDigits[] = "0123456789abcdef";

constexpr std::string_view kColumnSeparator = "  ";

std::string identity_formatter(std::string_view text) {
    return std::string(text);
}

constexpr std::array<TableColumn, 6> kListingColumns = {{
    {"Date", Align::kLeft, identity_formatter},
    {"Time", Align::kLeft, identity_formatter},
    {"Attr", Align::kLeft, identity_formatter},
    {"Size", Align::kRight, identity_formatter},
    {"Compressed", Align::kRight, identity_formatter},
    {"Name", Align::kLeft, identity_formatter},
}};

void append_padded(std::string& out, std::string_view text, std::size_t width, Align align) {
    const std::size_t display = utf8_code_point_count(text);
    const std::size_t padding = width > display ? width - display : 0;
    if (align == Align::kRight) {
        out.append(padding, ' ');
    }
    out.append(text);
    if (align == Align::kLeft) {
        out.append(padding, ' ');
    }
}

// Pads every column except the last one, so lines never end in spaces.
void append_row(std::string& out, const std::vector<std::string>& fields,
                const std::vector<std::size_t>& widths) {
    const std::array<TableColumn, 6>& columns = listing_columns();
    for (std::size_t column = 0; column < fields.size(); ++column) {
        if (column > 0) {
            out.append(kColumnSeparator);
        }
        if (column + 1 == fields.size()) {
            out.append(fields[column]);
        } else {
            append_padded(out, fields[column], widths[column], columns[column].align);
        }
    }
}

std::vector<std::string> normalize_row(const std::vector<std::string>& row) {
    const std::array<TableColumn, 6>& columns = listing_columns();
    std::vector<std::string> fields;
    fields.reserve(columns.size());
    for (std::size_t column = 0; column < columns.size(); ++column) {
        fields.push_back(column < row.size() ? columns[column].formatter(row[column]) : std::string());
    }
    // Anything past the sixth field belongs to the name (e.g. names with spaces).
    for (std::size_t column = columns.size(); column < row.size(); ++column) {
        if (!fields.back().empty()) {
            fields.back().push_back(' ');
        }
        fields.back() += row[column];
    }
    return fields;
}

std::int64_t floor_div(std::int64_t value, std::int64_t divisor) {
    std::int64_t quotient = value / divisor;
    if ((value % divisor != 0) && ((value < 0) != (divisor < 0))) {
        --quotient;
    }
    return quotient;
}

}  // namespace

std::string format_error(std::string_view message) {
    std::string text(kErrorPrefix);
    text.append(message);
    return text;
}

std::string format_warning(std::string_view message) {
    std::string text(kWarningPrefix);
    text.append(message);
    return text;
}

void print_error(std::ostream& out, std::string_view message) {
    out << format_error(message) << '\n';
}

void print_warning(std::ostream& out, std::string_view message) {
    out << format_warning(message) << '\n';
}

std::string schema_id(std::string_view command) {
    std::string id = "dgm.";
    id.append(command);
    id += "/1";
    return id;
}

std::string json_escape(std::string_view text) {
    // JSON strings must be valid UTF-8 (or escaped Unicode). TOC names may be
    // raw bytes (name_encoding = 1), so every ill-formed sequence is replaced
    // with U+FFFD instead of being copied through and corrupting the document.
    constexpr std::string_view kReplacement = "\xEF\xBF\xBD";  // U+FFFD
    std::string escaped;
    escaped.reserve(text.size());
    std::size_t index = 0;
    while (index < text.size()) {
        const char character = text[index];
        const auto byte = static_cast<unsigned char>(character);
        if (byte < 0x80) {
            switch (character) {
                case '"':
                    escaped += "\\\"";
                    break;
                case '\\':
                    escaped += "\\\\";
                    break;
                default:
                    if (byte < 0x20) {
                        escaped += "\\u00";
                        escaped.push_back(kHexDigits[(byte >> 4) & 0x0f]);
                        escaped.push_back(kHexDigits[byte & 0x0f]);
                    } else {
                        escaped.push_back(character);
                    }
                    break;
            }
            ++index;
            continue;
        }

        // Multi-byte sequence: expected length and payload bits from the lead.
        std::size_t length = 0;
        std::uint32_t code_point = 0;
        if ((byte & 0xE0) == 0xC0) {
            length = 2;
            code_point = byte & 0x1Fu;
        } else if ((byte & 0xF0) == 0xE0) {
            length = 3;
            code_point = byte & 0x0Fu;
        } else if ((byte & 0xF8) == 0xF0) {
            length = 4;
            code_point = byte & 0x07u;
        }

        std::size_t consumed = 1;  // the lead byte is always consumed
        bool well_formed = length != 0;
        for (std::size_t offset = 1; well_formed && offset < length; ++offset) {
            if (index + offset >= text.size()) {
                well_formed = false;
                break;
            }
            const auto continuation = static_cast<unsigned char>(text[index + offset]);
            if ((continuation & 0xC0) != 0x80) {
                well_formed = false;
                break;
            }
            code_point = (code_point << 6) | (continuation & 0x3Fu);
            ++consumed;
        }
        if (well_formed) {
            // Reject overlong forms, UTF-16 surrogates and values above U+10FFFF.
            constexpr std::uint32_t kMinimum[] = {0, 0, 0x80, 0x800, 0x10000};
            well_formed = code_point >= kMinimum[length] &&
                          !(code_point >= 0xD800 && code_point <= 0xDFFF) &&
                          code_point <= 0x10FFFF;
        }
        if (well_formed) {
            escaped.append(text.substr(index, length));
            index += length;
        } else {
            escaped.append(kReplacement);
            index += consumed;  // skip the valid prefix, retry at the bad byte
        }
    }
    return escaped;
}

void JsonWriter::prepare_value() {
    if (stack_.empty()) {
        return;  // a single top-level value: nothing to separate
    }
    Frame& parent = stack_.back();
    if (parent.object) {
        return;  // key() already wrote the separator and the colon
    }
    if (!parent.first) {
        buffer_.push_back(',');
    }
    parent.first = false;
}

JsonWriter& JsonWriter::begin_object() {
    prepare_value();
    buffer_.push_back('{');
    stack_.push_back(Frame{true, true});
    return *this;
}

JsonWriter& JsonWriter::end_object() {
    if (!stack_.empty() && stack_.back().object) {
        stack_.pop_back();
    }
    buffer_.push_back('}');
    return *this;
}

JsonWriter& JsonWriter::begin_array() {
    prepare_value();
    buffer_.push_back('[');
    stack_.push_back(Frame{false, true});
    return *this;
}

JsonWriter& JsonWriter::end_array() {
    if (!stack_.empty() && !stack_.back().object) {
        stack_.pop_back();
    }
    buffer_.push_back(']');
    return *this;
}

JsonWriter& JsonWriter::key(std::string_view name) {
    if (!stack_.empty() && stack_.back().object) {
        Frame& frame = stack_.back();
        if (!frame.first) {
            buffer_.push_back(',');
        }
        frame.first = false;
    }
    buffer_.push_back('"');
    buffer_ += json_escape(name);
    buffer_ += "\":";
    return *this;
}

JsonWriter& JsonWriter::value(std::string_view text) {
    prepare_value();
    buffer_.push_back('"');
    buffer_ += json_escape(text);
    buffer_.push_back('"');
    return *this;
}

JsonWriter& JsonWriter::value(const char* text) {
    return value(std::string_view(text == nullptr ? "" : text));
}

JsonWriter& JsonWriter::value(double number) {
    prepare_value();
    if (!std::isfinite(number)) {
        buffer_ += "null";
        return *this;
    }
    char chars[64];
    const std::to_chars_result result = std::to_chars(chars, chars + sizeof(chars), number);
    if (result.ec == std::errc()) {
        buffer_.append(chars, result.ptr);
    } else {
        buffer_ += "null";
    }
    return *this;
}

JsonWriter& JsonWriter::value(bool flag) {
    prepare_value();
    buffer_ += flag ? "true" : "false";
    return *this;
}

JsonWriter& JsonWriter::null_value() {
    prepare_value();
    buffer_ += "null";
    return *this;
}

const std::array<TableColumn, 6>& listing_columns() noexcept {
    return kListingColumns;
}

std::size_t utf8_code_point_count(std::string_view text) noexcept {
    std::size_t count = 0;
    for (const char character : text) {
        const auto byte = static_cast<unsigned char>(character);
        if ((byte & 0xC0) != 0x80) {
            ++count;  // lead byte of a code point; continuation bytes start with 10
        }
    }
    return count;
}

std::string format_timestamp(std::int64_t mtime_ns) {
    const std::int64_t seconds = floor_div(mtime_ns, 1'000'000'000);
    const std::int64_t days = floor_div(seconds, 86400);
    const std::int64_t seconds_of_day = seconds - days * 86400;

    // Civil date from days since 1970-01-01 (Howard Hinnant's algorithm).
    const std::int64_t shifted = days + 719468;
    const std::int64_t era = (shifted >= 0 ? shifted : shifted - 146096) / 146097;
    const auto day_of_era = static_cast<unsigned>(shifted - era * 146097);
    const unsigned year_of_era =
        (day_of_era - day_of_era / 1460 + day_of_era / 36524 - day_of_era / 146096) / 365;
    const std::int64_t year_base = static_cast<std::int64_t>(year_of_era) + era * 400;
    const unsigned day_of_year = day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
    const unsigned month_prime = (5 * day_of_year + 2) / 153;
    const unsigned day = day_of_year - (153 * month_prime + 2) / 5 + 1;
    const unsigned month = month_prime < 10 ? month_prime + 3 : month_prime - 9;
    const std::int64_t year = year_base + (month <= 2 ? 1 : 0);

    const auto hour = static_cast<unsigned>(seconds_of_day / 3600);
    const auto minute = static_cast<unsigned>((seconds_of_day % 3600) / 60);
    const auto second = static_cast<unsigned>(seconds_of_day % 60);

    char text[32];
    std::snprintf(text, sizeof(text), "%04lld-%02u-%02u %02u:%02u:%02u",
                  static_cast<long long>(year), month, day, hour, minute, second);
    return std::string(text);
}

std::string format_attr(std::uint32_t mode, std::uint32_t dos_attr) {
    constexpr std::uint32_t kFileTypeMask = 0170000u;
    constexpr std::uint32_t kDirectoryType = 0040000u;
    constexpr std::uint32_t kDosReadOnly = 0x01u;
    constexpr std::uint32_t kDosHidden = 0x02u;
    constexpr std::uint32_t kDosSystem = 0x04u;
    constexpr std::uint32_t kDosDirectory = 0x10u;
    constexpr std::uint32_t kDosArchive = 0x20u;

    std::string text = ".....";
    const bool directory = (mode & kFileTypeMask) == kDirectoryType || (dos_attr & kDosDirectory) != 0;
    if (directory) {
        text[0] = 'D';
    }
    if ((dos_attr & kDosReadOnly) != 0) {
        text[1] = 'R';
    }
    if ((dos_attr & kDosHidden) != 0) {
        text[2] = 'H';
    }
    if ((dos_attr & kDosSystem) != 0) {
        text[3] = 'S';
    }
    if ((dos_attr & kDosArchive) != 0) {
        text[4] = 'A';
    }
    return text;
}

std::string format_bytes(std::uint64_t bytes) {
    constexpr const char* kUnits[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    constexpr std::size_t kUnitCount = sizeof(kUnits) / sizeof(kUnits[0]);

    double value = static_cast<double>(bytes);
    std::size_t unit = 0;
    while (value >= 1024.0 && unit + 1 < kUnitCount) {
        value /= 1024.0;
        ++unit;
    }

    std::ostringstream stream;
    if (unit == 0) {
        stream << bytes << ' ' << kUnits[unit];
    } else {
        stream << std::fixed << std::setprecision(1) << value << ' ' << kUnits[unit];
    }
    return stream.str();
}

std::string format_listing_table(const std::vector<std::vector<std::string>>& rows,
                                 const std::vector<std::string>& totals) {
    std::vector<std::vector<std::string>> normalized;
    normalized.reserve(rows.size());
    for (const std::vector<std::string>& row : rows) {
        normalized.push_back(normalize_row(row));
    }

    std::vector<std::string> totals_row;
    if (!totals.empty()) {
        totals_row = normalize_row(totals);
    }

    std::vector<std::size_t> widths(kListingColumns.size(), 0);
    for (std::size_t column = 0; column < kListingColumns.size(); ++column) {
        widths[column] = utf8_code_point_count(kListingColumns[column].header);
    }
    for (const std::vector<std::string>& row : normalized) {
        for (std::size_t column = 0; column < row.size(); ++column) {
            widths[column] = std::max(widths[column], utf8_code_point_count(row[column]));
        }
    }
    if (!totals_row.empty()) {
        for (std::size_t column = 0; column < totals_row.size(); ++column) {
            widths[column] = std::max(widths[column], utf8_code_point_count(totals_row[column]));
        }
    }

    std::vector<std::string> lines;
    lines.reserve(normalized.size() + (totals_row.empty() ? 1 : 3));

    std::vector<std::string> header_fields;
    header_fields.reserve(kListingColumns.size());
    for (const TableColumn& column : kListingColumns) {
        header_fields.push_back(column.formatter(column.header));
    }
    std::string header;
    append_row(header, header_fields, widths);
    lines.push_back(std::move(header));

    for (const std::vector<std::string>& row : normalized) {
        std::string line;
        append_row(line, row, widths);
        lines.push_back(std::move(line));
    }

    if (!totals_row.empty()) {
        std::string separator;
        for (std::size_t column = 0; column < widths.size(); ++column) {
            if (column > 0) {
                separator.append(kColumnSeparator);
            }
            separator.append(widths[column], '-');
        }
        lines.push_back(std::move(separator));

        std::string line;
        append_row(line, totals_row, widths);
        lines.push_back(std::move(line));
    }

    std::string table;
    for (std::size_t line = 0; line < lines.size(); ++line) {
        if (line > 0) {
            table.push_back('\n');
        }
        table += lines[line];
    }
    return table;
}

}  // namespace digamma::cli
