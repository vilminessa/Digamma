#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace digamma::cli {

// Message prefixes used on stderr.
inline constexpr std::string_view kErrorPrefix = "dgm: error: ";
inline constexpr std::string_view kWarningPrefix = "dgm: warning: ";

[[nodiscard]] std::string format_error(std::string_view message);
[[nodiscard]] std::string format_warning(std::string_view message);
void print_error(std::ostream& out, std::string_view message);
void print_warning(std::ostream& out, std::string_view message);

// Schema identifier for machine-readable output: "dgm.<command>/1".
[[nodiscard]] std::string schema_id(std::string_view command);

// Escapes text for use inside a JSON string literal (RFC 8259). Quotes and
// backslashes are escaped, control characters become \u00XX, and valid UTF-8
// is passed through unchanged.
[[nodiscard]] std::string json_escape(std::string_view text);

// Minimal JSON writer: builds a compact JSON document without any external
// dependency. Values are appended through begin_object()/key()/value() calls.
// The chaining methods return *this and are deliberately not [[nodiscard]].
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

enum class Align {
    kLeft,
    kRight,
};

// One listing column. The formatter turns a raw cell into display text; it is
// the identity today but leaves room for size grouping or similar.
struct TableColumn {
    std::string_view header;
    Align align;
    std::string (*formatter)(std::string_view);
};

// The column specification of the archive listing:
//   Date Time Attr Size Compressed Name
[[nodiscard]] const std::array<TableColumn, 6>& listing_columns() noexcept;

// Number of UTF-8 code points (invalid bytes count as one each). Used for
// column widths, so Cyrillic names line up with ASCII ones.
[[nodiscard]] std::size_t utf8_code_point_count(std::string_view text) noexcept;

// "YYYY-MM-DD HH:MM:SS" in UTC from nanoseconds since the Unix epoch.
[[nodiscard]] std::string format_timestamp(std::int64_t mtime_ns);

// Five-character attribute column: D(rirectory) R(ead-only) H(idden)
// S(ystem) A(rchive); unused positions are '.'.
[[nodiscard]] std::string format_attr(std::uint32_t mode, std::uint32_t dos_attr);

// Human-readable byte count: "512 B", "1.5 KiB", "2.0 MiB".
[[nodiscard]] std::string format_bytes(std::uint64_t bytes);

// Formats archive listing rows with the columns from listing_columns().
// An optional totals row is printed after a dashed separator. Fields beyond
// the sixth are joined into Name.
[[nodiscard]] std::string format_listing_table(const std::vector<std::vector<std::string>>& rows,
                                              const std::vector<std::string>& totals = {});

}  // namespace digamma::cli
