#include "args.hpp"

#include <cstddef>
#include <iomanip>
#include <ostream>
#include <sstream>
#include <string_view>

#include "digamma/version.hpp"

namespace digamma::cli {
namespace {

struct CommandSpec {
    CommandKind kind;
    std::string_view name;   // short form, e.g. "a"
    std::string_view alias;  // long form, e.g. "add"
    std::string_view summary;
};

// Table of commands. Adding a command means adding a row here and a value to
// CommandKind; parsing and help output pick it up automatically.
constexpr CommandSpec kCommands[] = {
    {CommandKind::kAdd, "a", "add", "add files to the archive"},
    {CommandKind::kExtract, "x", "extract", "extract files with full paths"},
    {CommandKind::kExtractFlat, "e", "extract-flat", "extract files without paths"},
    {CommandKind::kList, "l", "list", "list archive contents"},
    {CommandKind::kTest, "t", "test", "test archive integrity"},
    {CommandKind::kUpdate, "u", "update", "update files in the archive"},
    {CommandKind::kDelete, "d", "delete", "delete files from the archive"},
    {CommandKind::kInfo, "i", "info", "show archive information"},
};

const CommandSpec* find_command(std::string_view token) {
    for (const CommandSpec& spec : kCommands) {
        if (token == spec.name || token == spec.alias) {
            return &spec;
        }
    }
    return nullptr;
}

bool starts_with(std::string_view text, std::string_view prefix) {
    return text.substr(0, prefix.size()) == prefix;
}

bool parse_level(std::string_view text, int& level) {
    if (text.empty() || text.size() > 1) {
        return false;  // only single digit levels 0..9 are supported
    }
    const char digit = text.front();
    if (digit < '0' || digit > '9') {
        return false;
    }
    level = digit - '0';
    return true;
}

ParseResult make_error(ParseError error, std::string message) {
    ParseResult result;
    result.error = error;
    result.message = std::move(message);
    return result;
}

}  // namespace

ParseResult parse(int argc, const char* const* argv) {
    ParseResult result;

    for (int index = 1; index < argc; ++index) {
        const std::string_view token = argv[index];

        if (token == "--version") {
            result.args.show_version = true;
            continue;
        }
        if (token == "--help" || token == "-h" || token == "h" || token == "help") {
            result.args.show_help = true;
            continue;
        }

        if (starts_with(token, "-")) {
            if (token == "-o" || starts_with(token, "-o")) {
                std::string value;
                if (token.size() > 2) {
                    value = token.substr(2);
                } else if (index + 1 < argc) {
                    value = argv[++index];
                } else {
                    return make_error(ParseError::kMissingValue, "option '-o' requires a directory");
                }
                result.args.options.output_dir = std::move(value);
                continue;
            }
            if (token == "-mx" || starts_with(token, "-mx=")) {
                if (token == "-mx") {
                    return make_error(ParseError::kMissingValue, "option '-mx' requires a value, e.g. -mx=9");
                }
                int level = 0;
                const std::string_view text = token.substr(4);
                if (!parse_level(text, level)) {
                    return make_error(ParseError::kInvalidValue,
                                      "invalid compression level '" + std::string(text) + "' (expected 0..9)");
                }
                result.args.options.level = level;
                continue;
            }
            if (token == "-x" || starts_with(token, "-x!")) {
                if (token == "-x") {
                    return make_error(ParseError::kMissingValue, "option '-x' requires a pattern, e.g. -x!*.tmp");
                }
                result.args.options.excludes.emplace_back(token.substr(3));
                continue;
            }
            return make_error(ParseError::kUnknownOption, "unknown option '" + std::string(token) + "'");
        }

        if (result.args.command == CommandKind::kNone) {
            const CommandSpec* spec = find_command(token);
            if (spec == nullptr) {
                return make_error(ParseError::kUnknownCommand, "unknown command '" + std::string(token) + "'");
            }
            result.args.command = spec->kind;
            result.args.command_name = std::string(token);
            continue;
        }

        result.args.operands.emplace_back(token);
    }

    return result;
}

void print_help(std::ostream& out) {
    out << "dgm " << kVersion << " (" << kProjectName << ") - archive tool\n\n";
    out << "Usage:\n";
    out << "  dgm <command> [<switches>...] <archive> [<files>...]\n\n";
    out << "Commands:\n";
    for (const CommandSpec& spec : kCommands) {
        std::ostringstream label;
        label << spec.name << ", " << spec.alias;
        out << "  " << std::left << std::setw(18) << label.str() << spec.summary << " (not implemented yet)\n";
    }
    out << "\nSwitches:\n";
    out << "  -oDIR             set output directory\n";
    out << "  -mx=N             set compression level, 0..9\n";
    out << "  -x!pattern        exclude files matching pattern\n";
    out << "  -h, --help        show this help\n";
    out << "  --version         show version\n\n";
    out << "Archives use the .v6 extension.\n";
}

}  // namespace digamma::cli
