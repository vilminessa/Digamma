#pragma once

#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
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
    kListFile,
};

// How existing files are treated during extraction.
enum class OverwriteMode {
    kAsk,
    kAll,
    kSkip,
    kRename,
    kRenameNew,
    kNone,
};

// How progress is reported.
enum class ProgressMode {
    kAuto,
    kBar,
    kPlain,
    kNone,
    kJson,
};

// Switches that are shared by all commands.
struct Options {
    std::optional<std::string> output_dir;  // -oDIR
    std::optional<int> level;               // -mx=N, 0..9
    std::vector<std::string> excludes;      // -x PAT, -x!PAT, --exclude PAT
    std::vector<std::string> includes;      // -i PAT, -i!PAT, --include PAT

    bool stdin_data = false;    // -si
    bool stdout_output = false; // -so

    bool multithread = false;          // -mmt, --threads
    std::optional<int> threads;        // empty means "automatic"

    OverwriteMode overwrite = OverwriteMode::kAsk;  // --overwrite, -y

    int quiet = 0;     // -q, --quiet (repeatable)
    int verbose = 0;   // -v, --verbose (repeatable)

    bool json = false;                          // --json
    ProgressMode progress = ProgressMode::kAuto;  // --progress, -bd
    bool dry_run = false;                      // --dry-run
    std::optional<std::string> codec;           // --codec=NAME

    // An empty string means "ask for the password later".
    std::optional<std::string> password;        // -p[PASS], --password[=PASS]
    bool no_auto_extension = false;             // --no-auto-ext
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
//
// Grammar: dgm <command> [archive] [items...] [options]
// Options may appear in any order and before the command. The i and h
// commands do not need an archive. A lone `--` ends option parsing.
ParseResult parse(int argc, const char* const* argv);

// Appends ".v6" to archive_path when it has no extension and the file does
// not exist yet. Returns the path unchanged otherwise.
std::string apply_auto_extension(std::string_view archive_path);

// Writes the short help text.
void print_help(std::ostream& out);

}  // namespace digamma::cli
