#include <cstddef>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "args.hpp"
#include "output.hpp"
#include "test.hpp"

using digamma::cli::CommandKind;
using digamma::cli::JsonWriter;
using digamma::cli::OverwriteMode;
using digamma::cli::ParseError;
using digamma::cli::ParseResult;
using digamma::cli::ProgressMode;

namespace {

ParseResult parse_args(std::initializer_list<const char*> args) {
    std::vector<const char*> argv(args);
    return digamma::cli::parse(static_cast<int>(argv.size()), argv.data());
}

std::string join(const std::vector<std::string>& values, std::string_view separator) {
    std::string text;
    for (std::size_t index = 0; index < values.size(); ++index) {
        if (index > 0) {
            text.append(separator);
        }
        text += values[index];
    }
    return text;
}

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

// --- argument parsing -------------------------------------------------------

TEST(stdin_and_stdout_switches) {
    const ParseResult result = parse_args({"dgm", "a", "-si", "-so", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE(result.args.options.stdin_data);
    REQUIRE(result.args.options.stdout_output);
}

TEST(multithread_auto) {
    const ParseResult result = parse_args({"dgm", "a", "-mmt", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE(result.args.options.multithread);
    REQUIRE(!result.args.options.threads.has_value());
}

TEST(multithread_count) {
    const ParseResult result = parse_args({"dgm", "a", "-mmt=4", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE(result.args.options.threads.has_value());
    REQUIRE_EQ(result.args.options.threads.value(), 4);
}

TEST(threads_long_option) {
    const ParseResult result = parse_args({"dgm", "a", "--threads=8", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.options.threads.value(), 8);
}

TEST(threads_invalid) {
    const ParseResult result = parse_args({"dgm", "a", "--threads=zero", "archive.v6"});
    REQUIRE(!result.ok());
    REQUIRE_EQ(result.error, ParseError::kInvalidValue);
}

TEST(yes_sets_overwrite_all) {
    const ParseResult result = parse_args({"dgm", "x", "-y", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.options.overwrite, OverwriteMode::kAll);
}

TEST(overwrite_long_option) {
    const ParseResult result = parse_args({"dgm", "x", "--overwrite=skip", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.options.overwrite, OverwriteMode::kSkip);
}

TEST(overwrite_invalid_mode) {
    const ParseResult result = parse_args({"dgm", "x", "--overwrite=maybe", "archive.v6"});
    REQUIRE(!result.ok());
    REQUIRE_EQ(result.error, ParseError::kInvalidValue);
}

TEST(exclude_with_space_and_bang_match) {
    const ParseResult spaced = parse_args({"dgm", "a", "-x", "*.tmp", "archive.v6"});
    REQUIRE(spaced.ok());
    REQUIRE_EQ(spaced.args.options.excludes.size(), std::size_t{1});
    REQUIRE_EQ(spaced.args.options.excludes.front(), std::string("*.tmp"));

    const ParseResult bang = parse_args({"dgm", "a", "-x!*.tmp", "archive.v6"});
    REQUIRE(bang.ok());
    REQUIRE_EQ(bang.args.options.excludes.size(), std::size_t{1});
    REQUIRE_EQ(bang.args.options.excludes.front(), std::string("*.tmp"));
}

TEST(exclude_repeated) {
    const ParseResult result =
        parse_args({"dgm", "a", "-x", "*.tmp", "--exclude", "*.log", "-x!cache", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.options.excludes.size(), std::size_t{3});
    REQUIRE_EQ(join(result.args.options.excludes, ","), std::string("*.tmp,*.log,cache"));
}

TEST(include_repeated) {
    const ParseResult result =
        parse_args({"dgm", "a", "-i", "*.cpp", "-i!*.h", "--include", "*.md", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.options.includes.size(), std::size_t{3});
    REQUIRE_EQ(join(result.args.options.includes, ","), std::string("*.cpp,*.h,*.md"));
}

TEST(verbose_and_quiet_counters) {
    const ParseResult verbose = parse_args({"dgm", "a", "-v", "-v", "archive.v6"});
    REQUIRE(verbose.ok());
    REQUIRE_EQ(verbose.args.options.verbose, 2);

    const ParseResult quiet = parse_args({"dgm", "a", "-q", "--quiet", "archive.v6"});
    REQUIRE(quiet.ok());
    REQUIRE_EQ(quiet.args.options.quiet, 2);
}

TEST(json_flag) {
    const ParseResult result = parse_args({"dgm", "a", "--json", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE(result.args.options.json);
}

TEST(progress_modes) {
    const ParseResult json = parse_args({"dgm", "a", "--progress=json", "archive.v6"});
    REQUIRE(json.ok());
    REQUIRE_EQ(json.args.options.progress, ProgressMode::kJson);

    const ParseResult disabled = parse_args({"dgm", "a", "-bd", "archive.v6"});
    REQUIRE(disabled.ok());
    REQUIRE_EQ(disabled.args.options.progress, ProgressMode::kNone);
}

TEST(progress_invalid_mode) {
    const ParseResult result = parse_args({"dgm", "a", "--progress=loud", "archive.v6"});
    REQUIRE(!result.ok());
    REQUIRE_EQ(result.error, ParseError::kInvalidValue);
}

TEST(dry_run_and_codec) {
    const ParseResult result = parse_args({"dgm", "a", "--dry-run", "--codec=lzma", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE(result.args.options.dry_run);
    REQUIRE(result.args.options.codec.has_value());
    REQUIRE_EQ(result.args.options.codec.value(), std::string("lzma"));
}

TEST(password_short) {
    const ParseResult result = parse_args({"dgm", "x", "-psecret", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE(result.args.options.password.has_value());
    REQUIRE_EQ(result.args.options.password.value(), std::string("secret"));
}

TEST(password_prompt) {
    const ParseResult result = parse_args({"dgm", "x", "-p", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE(result.args.options.password.has_value());
    REQUIRE(result.args.options.password->empty());
}

TEST(password_long) {
    const ParseResult result = parse_args({"dgm", "x", "--password=hunter2", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.options.password.value(), std::string("hunter2"));
}

TEST(no_auto_extension_flag) {
    const ParseResult result =
        parse_args({"dgm", "a", "--no-auto-ext", "digamma_missing_archive_9f3a"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.operands.front(), std::string("digamma_missing_archive_9f3a"));
}

TEST(double_dash_ends_options) {
    const ParseResult result = parse_args({"dgm", "a", "--", "archive.v6", "-mx=9"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.operands.size(), std::size_t{2});
    REQUIRE_EQ(result.args.operands[0], std::string("archive.v6"));
    REQUIRE_EQ(result.args.operands[1], std::string("-mx=9"));
    REQUIRE(!result.args.options.level.has_value());
}

TEST(list_file) {
    const std::filesystem::path path =
        std::filesystem::temp_directory_path() / "digamma_cli_list_9f3a.txt";
    {
        std::ofstream stream(path, std::ios::binary);
        REQUIRE(static_cast<bool>(stream));
        stream << "archive.v6\nfile.txt\n";
    }

    const std::string token = "@" + path.string();
    const ParseResult result = parse_args({"dgm", "a", token.c_str()});

    std::error_code error;
    std::filesystem::remove(path, error);

    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.operands.size(), std::size_t{2});
    REQUIRE_EQ(result.args.operands[0], std::string("archive.v6"));
    REQUIRE_EQ(result.args.operands[1], std::string("file.txt"));
}

TEST(list_file_missing) {
    const ParseResult result = parse_args({"dgm", "a", "@digamma_missing_list_9f3a.txt"});
    REQUIRE(!result.ok());
    REQUIRE_EQ(result.error, ParseError::kListFile);
}

TEST(auto_extension) {
    REQUIRE_EQ(digamma::cli::apply_auto_extension("digamma_missing_archive_9f3a"),
               std::string("digamma_missing_archive_9f3a.v6"));
    REQUIRE_EQ(digamma::cli::apply_auto_extension("archive.v6"), std::string("archive.v6"));

    const std::filesystem::path path =
        std::filesystem::temp_directory_path() / "digamma_cli_noext_9f3a";
    {
        std::ofstream stream(path, std::ios::binary);
        REQUIRE(static_cast<bool>(stream));
        stream << "data";
    }

    const std::string kept = digamma::cli::apply_auto_extension(path.string());

    std::error_code error;
    std::filesystem::remove(path, error);

    REQUIRE_EQ(kept, path.string());
}

TEST(parse_applies_auto_extension) {
    const ParseResult result = parse_args({"dgm", "a", "digamma_missing_archive_9f3a"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.operands.front(), std::string("digamma_missing_archive_9f3a.v6"));
}

TEST(info_needs_no_archive) {
    const ParseResult result = parse_args({"dgm", "i"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.command, CommandKind::kInfo);
    REQUIRE(result.args.operands.empty());
}

TEST(unknown_option_still_fails) {
    const ParseResult result = parse_args({"dgm", "a", "-z", "archive.v6"});
    REQUIRE(!result.ok());
    REQUIRE_EQ(result.error, ParseError::kUnknownOption);
}

// --- output helpers ---------------------------------------------------------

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
}

TEST(error_and_warning_format) {
    REQUIRE_EQ(digamma::cli::format_error("boom"), std::string("dgm: error: boom"));
    REQUIRE_EQ(digamma::cli::format_warning("careful"), std::string("dgm: warning: careful"));
}

TEST(listing_table) {
    const std::string table = digamma::cli::format_listing_table(
        {{"2026-01-02", "12:34:56", "A", "10", "8", "file.txt"}},
        {"", "", "", "10", "8", "1 file"});
    const std::vector<std::string> lines = split(table, '\n');
    REQUIRE_EQ(lines.size(), std::size_t{4});
    REQUIRE_EQ(lines[0].substr(0, 4), std::string("Date"));
    REQUIRE(lines[0].find("Compressed") != std::string::npos);
    REQUIRE(lines[1].find("file.txt") != std::string::npos);
    REQUIRE(lines[2].find("---") != std::string::npos);
    REQUIRE(lines[3].find("1 file") != std::string::npos);
    // Size is right aligned, so the row and the totals line up.
    REQUIRE_EQ(lines[1].find("10"), lines[3].find("10"));
}

TEST(listing_table_without_rows) {
    const std::string table = digamma::cli::format_listing_table({});
    const std::vector<std::string> lines = split(table, '\n');
    REQUIRE_EQ(lines.size(), std::size_t{1});
    REQUIRE_EQ(lines[0].substr(0, 4), std::string("Date"));
}
