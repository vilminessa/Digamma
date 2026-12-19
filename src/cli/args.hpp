#pragma once

#include <iosfwd>
#include <optional>
#include <string>
#include <vector>

namespace digamma::cli {

enum class CommandKind {
    kNone,
    kAdd,
    kExtract,
    kExtractFlat,
    kList,
    kTest,
    kUpdate,
    kDelete,
    kInfo,
};

enum class ParseError {
    kNone,
    kUnknownCommand,
    kUnknownOption,
    kMissingValue,
    kInvalidValue,
};

// Switches that are shared by all commands.
struct Options {
    std::optional<std::string> output_dir;  // -oDIR
    std::optional<int> level;               // -mx=N, 0..9
    std::vector<std::string> excludes;      // -x!pattern
};

struct ParsedArgs {
    CommandKind command = CommandKind::kNone;
    std::string command_name;          // the token as typed, for messages
    std::vector<std::string> operands;  // archive path followed by file names
    Options options;
    bool show_help = false;
    bool show_version = false;
};

struct ParseResult {
    ParseError error = ParseError::kNone;
    std::string message;  // human readable error, empty on success
    ParsedArgs args;

    [[nodiscard]] bool ok() const noexcept {
        return error == ParseError::kNone;
    }
};

// Parses dgm command-line arguments. argv[0] is the program name.
ParseResult parse(int argc, const char* const* argv);

// Writes the short help text.
void print_help(std::ostream& out);

}  // namespace digamma::cli
