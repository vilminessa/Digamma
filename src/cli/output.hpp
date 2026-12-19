#pragma once

#include <concepts>
#include <cstdint>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace digamma::cli {

// Message prefixes used on stderr.
inline constexpr std::string_view kErrorPrefix = "dgm: error: ";
inline constexpr std::string_view kWarningPrefix = "dgm: warning: ";

std::string format_error(std::string_view message);
std::string format_warning(std::string_view message);
void print_error(std::ostream& out, std::string_view message);
void print_warning(std::ostream& out, std::string_view message);

// Schema identifier for machine-readable output: "dgm.<command>/1".
std::string schema_id(std::string_view command);

// Escapes text for use inside a JSON string literal (RFC 8259). Quotes and
// backslashes are escaped, control characters become \u00XX, and valid UTF-8
// is passed through unchanged.
std::string json_escape(std::string_view text);

// Minimal JSON writer: builds a compact JSON document without any external
// dependency. Values are appended through begin_object()/key()/value() calls.
class JsonWriter {
public:
    JsonWriter& begin_object();
    JsonWriter& end_object();
    JsonWriter& begin_array();
    JsonWriter& end_array();

    JsonWriter& key(std::string_view name);

    JsonWriter& value(std::string_view text);
    JsonWriter& value(const char* text);
    JsonWriter& value(double number);
    JsonWriter& value(bool flag);
    JsonWriter& null_value();

    template <typename T>
        requires std::integral<T> && (!std::same_as<T, bool>)
    JsonWriter& value(T number) {
        prepare_value();
        buffer_ += std::to_string(number);
        return *this;
    }

    [[nodiscard]] const std::string& str() const noexcept {
        return buffer_;
    }

    [[nodiscard]] bool empty() const noexcept {
        return buffer_.empty();
    }

private:
    struct Frame {
        bool object = false;
        bool first = true;
    };

    void prepare_value();

    std::string buffer_;
    std::vector<Frame> stack_;
};

// Formats archive listing rows with the columns
//   Date Time Attr Size Compressed Name
// Date, Time, Attr and Name are left aligned; Size and Compressed are right
// aligned. An optional totals row is printed after a dashed separator.
// Fields beyond the sixth are joined into Name.
std::string format_listing_table(const std::vector<std::vector<std::string>>& rows,
                                 const std::vector<std::string>& totals = {});

}  // namespace digamma::cli
