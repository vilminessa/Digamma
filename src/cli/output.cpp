#include "output.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <system_error>

namespace digamma::cli {
namespace {

constexpr char kHexDigits[] = "0123456789abcdef";

constexpr std::array<std::string_view, 6> kListingHeaders = {
    "Date", "Time", "Attr", "Size", "Compressed", "Name",
};

// Size-like columns are right aligned, everything else is left aligned.
constexpr std::array<bool, 6> kListingRightAligned = {false, false, false, true, true, false};

constexpr std::string_view kColumnSeparator = "  ";

void append_padded(std::string& out, std::string_view text, std::size_t width, bool right_aligned) {
    const std::size_t padding = width > text.size() ? width - text.size() : 0;
    if (right_aligned) {
        out.append(padding, ' ');
    }
    out.append(text);
    if (!right_aligned) {
        out.append(padding, ' ');
    }
}

// Pads every column except the last one, so lines never end in spaces.
void append_row(std::string& out, const std::vector<std::string>& fields,
                const std::vector<std::size_t>& widths) {
    for (std::size_t column = 0; column < fields.size(); ++column) {
        if (column > 0) {
            out.append(kColumnSeparator);
        }
        if (column + 1 == fields.size()) {
            out.append(fields[column]);
        } else {
            append_padded(out, fields[column], widths[column], kListingRightAligned[column]);
        }
    }
}

std::vector<std::string> normalize_row(const std::vector<std::string>& row) {
    constexpr std::size_t kColumns = kListingHeaders.size();
    std::vector<std::string> fields;
    fields.reserve(kColumns);
    for (std::size_t column = 0; column < kColumns; ++column) {
        fields.push_back(column < row.size() ? row[column] : std::string());
    }
    // Anything past the sixth field belongs to the name (e.g. names with spaces).
    for (std::size_t column = kColumns; column < row.size(); ++column) {
        if (!fields[kColumns - 1].empty()) {
            fields[kColumns - 1].push_back(' ');
        }
        fields[kColumns - 1] += row[column];
    }
    return fields;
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
    std::string escaped;
    escaped.reserve(text.size());
    for (const char character : text) {
        const auto byte = static_cast<unsigned char>(character);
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

    std::vector<std::size_t> widths(kListingHeaders.size(), 0);
    for (std::size_t column = 0; column < kListingHeaders.size(); ++column) {
        widths[column] = kListingHeaders[column].size();
    }
    for (const std::vector<std::string>& row : normalized) {
        for (std::size_t column = 0; column < row.size(); ++column) {
            widths[column] = std::max(widths[column], row[column].size());
        }
    }
    if (!totals_row.empty()) {
        for (std::size_t column = 0; column < totals_row.size(); ++column) {
            widths[column] = std::max(widths[column], totals_row[column].size());
        }
    }

    std::vector<std::string> lines;
    lines.reserve(normalized.size() + (totals_row.empty() ? 1 : 3));

    std::vector<std::string> header_fields;
    header_fields.reserve(kListingHeaders.size());
    for (const std::string_view header : kListingHeaders) {
        header_fields.emplace_back(header);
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
