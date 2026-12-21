#include <cstddef>
#include <initializer_list>
#include <string>
#include <vector>

#include "args.hpp"
#include "test.hpp"

using digamma::cli::CommandKind;
using digamma::cli::ParseError;
using digamma::cli::ParseResult;

namespace {

ParseResult parse_args(std::initializer_list<const char*> args) {
    std::vector<std::string> argv;
    argv.reserve(args.size());
    for (const char* arg : args) {
        argv.emplace_back(arg);
    }
    return digamma::cli::parse(argv);
}

}  // namespace

TEST(version_flag) {
    const ParseResult result = parse_args({"dgm", "--version"});
    REQUIRE(result.ok());
    REQUIRE(result.args.show_version);
    REQUIRE(!result.args.show_help);
}

TEST(help_command) {
    const ParseResult result = parse_args({"dgm", "h"});
    REQUIRE(result.ok());
    REQUIRE(result.args.show_help);
}

TEST(no_arguments) {
    const ParseResult result = parse_args({"dgm"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.command, CommandKind::kNone);
    REQUIRE(result.args.operands.empty());
}

TEST(unknown_command) {
    const ParseResult result = parse_args({"dgm", "bogus"});
    REQUIRE(!result.ok());
    REQUIRE_EQ(result.error, ParseError::kUnknownCommand);
    REQUIRE_EQ(result.message, std::string("unknown command 'bogus'"));
}

TEST(unknown_option) {
    const ParseResult result = parse_args({"dgm", "a", "-z", "archive.v6"});
    REQUIRE(!result.ok());
    REQUIRE_EQ(result.error, ParseError::kUnknownOption);
}

TEST(compression_level) {
    const ParseResult result = parse_args({"dgm", "a", "-mx=9", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.command, CommandKind::kAdd);
    REQUIRE(result.args.options.level.has_value());
    REQUIRE_EQ(result.args.options.level.value(), 9);
}

TEST(compression_level_out_of_range) {
    const ParseResult result = parse_args({"dgm", "a", "-mx=10", "archive.v6"});
    REQUIRE(!result.ok());
    REQUIRE_EQ(result.error, ParseError::kInvalidValue);
}

TEST(output_directory) {
    const ParseResult result = parse_args({"dgm", "x", "-oout", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.command, CommandKind::kExtract);
    REQUIRE(result.args.options.output_dir.has_value());
    REQUIRE_EQ(result.args.options.output_dir.value(), std::string("out"));
}

TEST(exclude_pattern) {
    const ParseResult result = parse_args({"dgm", "a", "-x!*.tmp", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.options.excludes.size(), std::size_t{1});
    REQUIRE_EQ(result.args.options.excludes.front(), std::string("*.tmp"));
}

TEST(codec_option) {
    const ParseResult result = parse_args({"dgm", "a", "--codec=dglz2", "archive.v6", "file.txt"});
    REQUIRE(result.ok());
    REQUIRE(result.args.options.codec.has_value());
    REQUIRE_EQ(result.args.options.codec.value(), std::string("dglz2"));

    // Long names also work with a single dash.
    const ParseResult alias = parse_args({"dgm", "a", "-codec=store", "archive.v6", "file.txt"});
    REQUIRE(alias.ok());
    REQUIRE_EQ(alias.args.options.codec.value(), std::string("store"));
}

TEST(codec_option_requires_a_name) {
    const ParseResult empty = parse_args({"dgm", "a", "--codec=", "archive.v6", "file.txt"});
    REQUIRE(!empty.ok());
    REQUIRE_EQ(empty.error, ParseError::kInvalidValue);

    const ParseResult missing = parse_args({"dgm", "a", "--codec", "archive.v6", "file.txt"});
    REQUIRE(!missing.ok());
    REQUIRE_EQ(missing.error, ParseError::kMissingValue);
}

TEST(operands_after_command) {
    const ParseResult result = parse_args({"dgm", "a", "archive.v6", "file.txt"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.operands.size(), std::size_t{2});
    REQUIRE_EQ(result.args.operands[0], std::string("archive.v6"));
    REQUIRE_EQ(result.args.operands[1], std::string("file.txt"));
}
