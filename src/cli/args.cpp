#include "args.hpp"

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <ostream>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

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

bool parse_count(std::string_view text, int& value) {
    if (text.empty()) {
        return false;
    }
    long long result = 0;
    for (const char digit : text) {
        if (digit < '0' || digit > '9') {
            return false;
        }
        result = result * 10 + (digit - '0');
        if (result > 1000000) {
            return false;  // keep the result far away from overflow
        }
    }
    value = static_cast<int>(result);
    return true;
}

std::optional<OverwriteMode> parse_overwrite(std::string_view text) {
    if (text == "all") {
        return OverwriteMode::kAll;
    }
    if (text == "skip") {
        return OverwriteMode::kSkip;
    }
    if (text == "rename") {
        return OverwriteMode::kRename;
    }
    if (text == "rename-new") {
        return OverwriteMode::kRenameNew;
    }
    if (text == "none") {
        return OverwriteMode::kNone;
    }
    if (text == "ask") {
        return OverwriteMode::kAsk;
    }
    return std::nullopt;
}

std::optional<ProgressMode> parse_progress(std::string_view text) {
    if (text == "auto") {
        return ProgressMode::kAuto;
    }
    if (text == "bar") {
        return ProgressMode::kBar;
    }
    if (text == "plain") {
        return ProgressMode::kPlain;
    }
    if (text == "none") {
        return ProgressMode::kNone;
    }
    if (text == "json") {
        return ProgressMode::kJson;
    }
    return std::nullopt;
}

ParseResult make_error(ParseError error, std::string message) {
    ParseResult result;
    result.error = error;
    result.message = std::move(message);
    return result;
}

// One argument after @listfile expansion. Lines coming from a list file are
// not expanded again, so a self-referencing list cannot loop forever.
struct Token {
    std::string text;
    bool expandable = true;
};

bool read_list_file(const std::string& path, std::vector<std::string>& lines, std::string& error) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        error = "cannot open list file '" + path + "'";
        return false;
    }

    std::string line;
    bool first = true;
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();  // tolerate CRLF list files
        }
        if (first && starts_with(line, "\xEF\xBB\xBF")) {
            line.erase(0, 3);  // strip a UTF-8 byte order mark
        }
        first = false;
        if (!line.empty()) {
            lines.push_back(std::move(line));
        }
    }
    return true;
}

}  // namespace

ParseResult parse(int argc, const char* const* argv) {
    ParseResult result;

    std::vector<Token> tokens;
    tokens.reserve(argc > 0 ? static_cast<std::size_t>(argc - 1) : 0);
    for (int index = 1; index < argc; ++index) {
        tokens.push_back(Token{argv[index], true});
    }

    // @listfile: replace the argument with the lines of the file. This runs
    // before parsing so option values can also come from a list; a `--`
    // stops the expansion. Lines from a list are not expanded again.
    {
        std::size_t index = 0;
        bool ended = false;
        while (index < tokens.size()) {
            if (tokens[index].text == "--") {
                ended = true;
                ++index;
                continue;
            }
            if (ended || !tokens[index].expandable || !starts_with(tokens[index].text, "@")) {
                ++index;
                continue;
            }

            std::vector<std::string> lines;
            std::string error;
            if (!read_list_file(tokens[index].text.substr(1), lines, error)) {
                return make_error(ParseError::kListFile, std::move(error));
            }

            std::vector<Token> replacements;
            replacements.reserve(lines.size());
            for (std::string& line : lines) {
                replacements.push_back(Token{std::move(line), false});
            }
            const std::size_t count = replacements.size();
            tokens.erase(tokens.begin() + static_cast<std::ptrdiff_t>(index));
            tokens.insert(tokens.begin() + static_cast<std::ptrdiff_t>(index),
                          std::make_move_iterator(replacements.begin()),
                          std::make_move_iterator(replacements.end()));
            index += count;  // the inserted lines are not expanded again
        }
    }

    Options& options = result.args.options;
    bool options_ended = false;

    for (std::size_t index = 0; index < tokens.size(); ++index) {
        const std::string& stored = tokens[index].text;
        const std::string_view token = stored;

        if (!options_ended && token == "--") {
            options_ended = true;
            continue;
        }

        if (!options_ended && starts_with(token, "-")) {
            // Long options.
            if (token == "--version") {
                result.args.show_version = true;
                continue;
            }
            if (token == "--help") {
                result.args.show_help = true;
                continue;
            }
            if (token == "--quiet") {
                ++options.quiet;
                continue;
            }
            if (token == "--verbose") {
                ++options.verbose;
                continue;
            }
            if (token == "--json") {
                options.json = true;
                continue;
            }
            if (token == "--yes") {
                options.overwrite = OverwriteMode::kAll;
                continue;
            }
            if (token == "--dry-run") {
                options.dry_run = true;
                continue;
            }
            if (token == "--no-auto-ext") {
                options.no_auto_extension = true;
                continue;
            }
            if (token == "--password") {
                options.password = std::string();
                continue;
            }
            if (starts_with(token, "--password=")) {
                options.password = std::string(token.substr(11));
                continue;
            }
            if (token == "--overwrite" || starts_with(token, "--overwrite=")) {
                if (token == "--overwrite") {
                    return make_error(ParseError::kMissingValue,
                                      "option '--overwrite' requires a mode, e.g. --overwrite=skip");
                }
                const std::string_view text = token.substr(12);
                const std::optional<OverwriteMode> mode = parse_overwrite(text);
                if (!mode.has_value()) {
                    return make_error(ParseError::kInvalidValue,
                                      "invalid overwrite mode '" + std::string(text) +
                                          "' (expected all, skip, rename, rename-new, none or ask)");
                }
                options.overwrite = *mode;
                continue;
            }
            if (token == "--progress" || starts_with(token, "--progress=")) {
                if (token == "--progress") {
                    return make_error(ParseError::kMissingValue,
                                      "option '--progress' requires a mode, e.g. --progress=plain");
                }
                const std::string_view text = token.substr(11);
                const std::optional<ProgressMode> mode = parse_progress(text);
                if (!mode.has_value()) {
                    return make_error(ParseError::kInvalidValue,
                                      "invalid progress mode '" + std::string(text) +
                                          "' (expected auto, bar, plain, none or json)");
                }
                options.progress = *mode;
                continue;
            }
            if (token == "--threads" || starts_with(token, "--threads=")) {
                if (token == "--threads") {
                    return make_error(ParseError::kMissingValue,
                                      "option '--threads' requires a value, e.g. --threads=4");
                }
                const std::string_view text = token.substr(10);
                int threads = 0;
                if (!parse_count(text, threads) || threads < 1) {
                    return make_error(ParseError::kInvalidValue,
                                      "invalid thread count '" + std::string(text) + "'");
                }
                options.multithread = true;
                options.threads = threads;
                continue;
            }
            if (token == "--codec" || starts_with(token, "--codec=")) {
                if (token == "--codec") {
                    return make_error(ParseError::kMissingValue,
                                      "option '--codec' requires a name, e.g. --codec=lzma");
                }
                const std::string_view text = token.substr(8);
                if (text.empty()) {
                    return make_error(ParseError::kInvalidValue, "option '--codec' requires a name");
                }
                options.codec = std::string(text);
                continue;
            }
            if (token == "--exclude" || starts_with(token, "--exclude=")) {
                if (starts_with(token, "--exclude=")) {
                    options.excludes.emplace_back(token.substr(10));
                } else if (index + 1 < tokens.size()) {
                    options.excludes.push_back(tokens[++index].text);
                } else {
                    return make_error(ParseError::kMissingValue,
                                      "option '--exclude' requires a pattern");
                }
                continue;
            }
            if (token == "--include" || starts_with(token, "--include=")) {
                if (starts_with(token, "--include=")) {
                    options.includes.emplace_back(token.substr(10));
                } else if (index + 1 < tokens.size()) {
                    options.includes.push_back(tokens[++index].text);
                } else {
                    return make_error(ParseError::kMissingValue,
                                      "option '--include' requires a pattern");
                }
                continue;
            }

            // Short options.
            if (token == "-h") {
                result.args.show_help = true;
                continue;
            }
            if (token == "-si") {
                options.stdin_data = true;
                continue;
            }
            if (token == "-so") {
                options.stdout_output = true;
                continue;
            }
            if (token == "-y") {
                options.overwrite = OverwriteMode::kAll;
                continue;
            }
            if (token == "-q") {
                ++options.quiet;
                continue;
            }
            if (token == "-v") {
                ++options.verbose;
                continue;
            }
            if (token == "-bd") {
                options.progress = ProgressMode::kNone;
                continue;
            }
            if (token == "-mmt" || starts_with(token, "-mmt=")) {
                if (token == "-mmt") {
                    options.multithread = true;
                    options.threads.reset();  // automatic
                    continue;
                }
                const std::string_view text = token.substr(5);
                int threads = 0;
                if (!parse_count(text, threads) || threads < 1) {
                    return make_error(ParseError::kInvalidValue,
                                      "invalid thread count '" + std::string(text) + "'");
                }
                options.multithread = true;
                options.threads = threads;
                continue;
            }
            if (token == "-o" || starts_with(token, "-o")) {
                std::string value;
                if (token.size() > 2) {
                    value = token.substr(2);
                } else if (index + 1 < tokens.size()) {
                    value = tokens[++index].text;
                } else {
                    return make_error(ParseError::kMissingValue, "option '-o' requires a directory");
                }
                options.output_dir = std::move(value);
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
                options.level = level;
                continue;
            }
            if (token == "-x" || starts_with(token, "-x!")) {
                if (token == "-x") {
                    if (index + 1 >= tokens.size()) {
                        return make_error(ParseError::kMissingValue,
                                          "option '-x' requires a pattern, e.g. -x!*.tmp");
                    }
                    options.excludes.push_back(tokens[++index].text);
                } else {
                    options.excludes.emplace_back(token.substr(3));
                }
                continue;
            }
            if (token == "-i" || starts_with(token, "-i!")) {
                if (token == "-i") {
                    if (index + 1 >= tokens.size()) {
                        return make_error(ParseError::kMissingValue,
                                          "option '-i' requires a pattern, e.g. -i!*.txt");
                    }
                    options.includes.push_back(tokens[++index].text);
                } else {
                    options.includes.emplace_back(token.substr(3));
                }
                continue;
            }
            if (token == "-p") {
                options.password = std::string();
                continue;
            }
            if (starts_with(token, "-p")) {
                options.password = std::string(token.substr(2));
                continue;
            }

            return make_error(ParseError::kUnknownOption, "unknown option '" + stored + "'");
        }

        if (!options_ended && (token == "h" || token == "help")) {
            result.args.show_help = true;
            continue;
        }

        if (result.args.command == CommandKind::kNone) {
            const CommandSpec* spec = find_command(token);
            if (spec == nullptr) {
                return make_error(ParseError::kUnknownCommand, "unknown command '" + stored + "'");
            }
            result.args.command = spec->kind;
            result.args.command_name = stored;
            continue;
        }

        result.args.operands.push_back(stored);
    }

    // The first operand is the archive path: give it the .v6 extension when
    // the user omitted it and the file does not exist yet.
    if (!options.no_auto_extension && result.args.command != CommandKind::kNone &&
        !result.args.operands.empty()) {
        result.args.operands.front() = apply_auto_extension(result.args.operands.front());
    }

    return result;
}

std::string apply_auto_extension(std::string_view archive_path) {
    if (archive_path.empty()) {
        return std::string(archive_path);
    }

    const std::filesystem::path path{std::string(archive_path)};
    if (path.has_extension()) {
        return std::string(archive_path);
    }

    std::error_code error;
    if (std::filesystem::exists(path, error)) {
        return std::string(archive_path);
    }

    std::filesystem::path extended = path;
    extended += ".v6";
    return extended.string();
}

void print_help(std::ostream& out) {
    out << "dgm " << kVersion << " (" << kProjectName << ") - archive tool\n\n";
    out << "Usage:\n";
    out << "  dgm <command> [<archive>] [<items>...] [<switches>...]\n";
    out << "  dgm i|<switches>            show archive information\n";
    out << "  dgm h                       show this help\n\n";
    out << "Commands:\n";
    for (const CommandSpec& spec : kCommands) {
        std::ostringstream label;
        label << spec.name << ", " << spec.alias;
        out << "  " << std::left << std::setw(18) << label.str() << spec.summary << " (not implemented yet)\n";
    }
    out << "\nSwitches:\n";
    out << "  -oDIR             set output directory\n";
    out << "  -mx=N             set compression level, 0..9\n";
    out << "  -si               read data from stdin\n";
    out << "  -so               write extracted data to stdout\n";
    out << "  -mmt[=N]          use N threads (no N: automatic)\n";
    out << "  --threads=N       use N threads\n";
    out << "  -x PAT, -x!PAT    exclude files matching pattern (repeatable)\n";
    out << "  --exclude PAT     exclude files matching pattern (repeatable)\n";
    out << "  -i PAT, -i!PAT    include files matching pattern (repeatable)\n";
    out << "  --include PAT     include files matching pattern (repeatable)\n";
    out << "  -y, --yes         overwrite all files (same as --overwrite=all)\n";
    out << "  --overwrite=MODE  all, skip, rename, rename-new, none or ask\n";
    out << "  -q, --quiet       reduce output (repeatable)\n";
    out << "  -v, --verbose     increase output (repeatable)\n";
    out << "  --json            emit machine-readable JSON\n";
    out << "  --progress=MODE   auto, bar, plain, none or json\n";
    out << "  -bd               disable progress (same as --progress=none)\n";
    out << "  --dry-run         show what would be done without changing anything\n";
    out << "  --codec=NAME      select a compression codec\n";
    out << "  -p[PASS]          set a password (prompted when PASS is omitted)\n";
    out << "  --password[=PASS] set a password\n";
    out << "  --no-auto-ext     do not append .v6 to the archive name\n";
    out << "  --                end of switches\n";
    out << "  -h, --help        show this help\n";
    out << "  --version         show version\n\n";
    out << "Archives use the .v6 extension.\n";
}

}  // namespace digamma::cli
