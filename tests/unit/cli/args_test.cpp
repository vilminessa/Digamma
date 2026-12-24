#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <sstream>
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

TEST(max_decode_memory_option) {
    const ParseResult plain = parse_args({"dgm", "x", "--max-decode-memory=64", "archive.v6"});
    REQUIRE(plain.ok());
    REQUIRE(plain.args.options.max_decode_memory.has_value());
    REQUIRE_EQ(*plain.args.options.max_decode_memory, std::uint64_t{64} << 20);

    const ParseResult suffixed = parse_args({"dgm", "t", "--max-decode-memory=1G", "archive.v6"});
    REQUIRE(suffixed.ok());
    REQUIRE_EQ(*suffixed.args.options.max_decode_memory, std::uint64_t{1} << 30);
}

TEST(max_decode_memory_option_rejects_bad_values) {
    for (const char* value : {"", "0", "abc", "12X"}) {
        const std::vector<std::string> argv = {"dgm", "x",
                                              std::string("--max-decode-memory=") + value,
                                              "archive.v6"};
        const ParseResult result = digamma::cli::parse(argv);
        REQUIRE(!result.ok());
        REQUIRE_EQ(result.error, ParseError::kInvalidValue);
    }
    const ParseResult missing = parse_args({"dgm", "x", "--max-decode-memory", "archive.v6"});
    REQUIRE(!missing.ok());
    REQUIRE_EQ(missing.error, ParseError::kMissingValue);
}

TEST(help_lists_max_decode_memory) {
    std::ostringstream out;
    digamma::cli::print_help(out);
    REQUIRE(out.str().find("--max-decode-memory") != std::string::npos);
}

TEST(block_alignment_option) {
    const ParseResult plain = parse_args({"dgm", "a", "--block-alignment=512", "archive.v6", "f"});
    REQUIRE(plain.ok());
    REQUIRE_EQ(plain.args.options.block_alignment, std::uint32_t{512});

    const ParseResult suffixed =
        parse_args({"dgm", "a", "--block-alignment=64K", "archive.v6", "f"});
    REQUIRE(suffixed.ok());
    REQUIRE_EQ(suffixed.args.options.block_alignment, std::uint32_t{65536});

    // The default stays the .v6 default.
    const ParseResult untouched = parse_args({"dgm", "a", "archive.v6", "f"});
    REQUIRE(untouched.ok());
    REQUIRE_EQ(untouched.args.options.block_alignment, std::uint32_t{4096});

    // Long names also work with a single dash.
    const ParseResult alias =
        parse_args({"dgm", "a", "-block-alignment=4096", "archive.v6", "f"});
    REQUIRE(alias.ok());
    REQUIRE_EQ(alias.args.options.block_alignment, std::uint32_t{4096});
}

TEST(block_alignment_option_rejects_bad_values) {
    for (const char* value : {"", "0", "1024", "4M", "abc", "512X"}) {
        const std::vector<std::string> argv = {"dgm", "a",
                                              std::string("--block-alignment=") + value,
                                              "archive.v6", "file.txt"};
        const ParseResult result = digamma::cli::parse(argv);
        REQUIRE(!result.ok());
        REQUIRE_EQ(result.error, ParseError::kInvalidValue);
    }
    // The value is required and must be attached with '='.
    const ParseResult missing =
        parse_args({"dgm", "a", "--block-alignment", "archive.v6", "file.txt"});
    REQUIRE(!missing.ok());
    REQUIRE_EQ(missing.error, ParseError::kMissingValue);
}

TEST(help_lists_block_alignment) {
    std::ostringstream out;
    digamma::cli::print_help(out);
    REQUIRE(out.str().find("--block-alignment") != std::string::npos);
}

TEST(block_size_option) {
    // The default is the .v6 default (4 MiB).
    const ParseResult untouched = parse_args({"dgm", "a", "archive.v6", "f"});
    REQUIRE(untouched.ok());
    REQUIRE_EQ(untouched.args.options.block_size, std::uint32_t{4u * 1024u * 1024u});

    struct Case {
        const char* text;
        std::uint32_t expected;
    };
    constexpr Case cases[] = {
        {"256K", 256u * 1024u},
        {"4M", 4u * 1024u * 1024u},
        {"16M", 16u * 1024u * 1024u},
        {"256M", 256u * 1024u * 1024u},
        {"262144", 256u * 1024u},
        {"4194304", 4u * 1024u * 1024u},
        {"1m", 1024u * 1024u},
    };
    for (const Case& item : cases) {
        const std::vector<std::string> argv = {"dgm", "a",
                                               std::string("--block-size=") + item.text,
                                               "archive.v6", "f"};
        const ParseResult result = digamma::cli::parse(argv);
        REQUIRE(result.ok());
        REQUIRE_EQ(result.args.options.block_size, item.expected);
    }

    // Long names also work with a single dash.
    const ParseResult alias =
        parse_args({"dgm", "a", "-block-size=512K", "archive.v6", "f"});
    REQUIRE(alias.ok());
    REQUIRE_EQ(alias.args.options.block_size, std::uint32_t{512u * 1024u});
}

TEST(block_size_option_rejects_bad_values) {
    for (const char* value : {"", "0", "128K", "512M", "4097", "abc", "4X",
                               "99999999999999999999"}) {
        const std::vector<std::string> argv = {"dgm", "a",
                                               std::string("--block-size=") + value,
                                               "archive.v6", "file.txt"};
        const ParseResult result = digamma::cli::parse(argv);
        REQUIRE(!result.ok());
        REQUIRE_EQ(result.error, ParseError::kInvalidValue);
    }
    // The value is required and must be attached with '='.
    const ParseResult missing = parse_args({"dgm", "a", "--block-size", "archive.v6", "file.txt"});
    REQUIRE(!missing.ok());
    REQUIRE_EQ(missing.error, ParseError::kMissingValue);
}

TEST(help_lists_block_size) {
    std::ostringstream out;
    digamma::cli::print_help(out);
    REQUIRE(out.str().find("--block-size") != std::string::npos);
}

TEST(operands_after_command) {
    const ParseResult result = parse_args({"dgm", "a", "archive.v6", "file.txt"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.operands.size(), std::size_t{2});
    REQUIRE_EQ(result.args.operands[0], std::string("archive.v6"));
    REQUIRE_EQ(result.args.operands[1], std::string("file.txt"));
}
