#pragma once

#include <cstdint>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "digamma/core/resources.hpp"
#include "digamma/format/constants.hpp"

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
    kNoCommand,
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
    std::optional<std::string> output_dir;  // -oDIR, -o DIR
    std::optional<int> level;               // -mx=N, -mxN, 0..9
    std::vector<std::string> excludes;      // -x PAT, -x!PAT, --exclude PAT
    std::vector<std::string> includes;      // -i PAT, -i!PAT, --include PAT

    bool stdin_data = false;    // -si
    bool stdout_output = false; // -so

    bool multithread = false;          // -mmt, --threads
    std::optional<int> threads;        // empty means "automatic"

    OverwriteMode overwrite = OverwriteMode::kAsk;  // --overwrite, -y

    int quiet = 0;     // -q, --quiet (repeatable)
    int verbose = 0;   // -v, --verbose (repeatable)

    bool json = false;                            // --json
    ProgressMode progress = ProgressMode::kAuto;  // --progress, -bd
    bool dry_run = false;                         // --dry-run
    std::optional<std::string> codec;              // --codec=NAME
    bool strict_checksums = false;                 // --strict-checksums
    // --block-alignment=SIZE: alignment of block starts for add (512, 4096
    // or 65536 bytes; the default is 4096).
    std::uint32_t block_alignment = format::kDefaultBlockAlignment;
    // --block-size=SIZE: target size of one solid block for add, a multiple
    // of 4096 in [256 KiB, 256 MiB] (the default is 4 MiB).
    std::uint32_t block_size = format::kDefaultBlockSize;
    // --max-decode-memory=SIZE: cap on the estimated peak memory of decoding
    // one block (DGLZ2); applied process-wide while the command runs.
    std::optional<std::uint64_t> max_decode_memory;

    // An empty string means "ask for the password later".
    std::optional<std::string> password;  // -p[PASS], --password[=PASS]
    bool no_auto_extension = false;       // --no-auto-ext

    // Requested compute resources: --device, --cpu-fallback/--no-cpu-fallback
    // and --gpu-max-memory. The device forms are:
    //   auto       -> device nullopt (leave the fallback flag unchanged)
    //   cpu        -> device -1
    //   gpu        -> device nullopt, allow_cpu_fallback = false
    //   gpu:N or N -> device N, allow_cpu_fallback = false
    core::ResourceLimits resources;
    // True when any --device/--cpu-fallback/--no-cpu-fallback/--gpu-max-memory
    // switch was given (even one that equals the default), so commands can
    // reject resource options they do not support.
    bool resources_requested = false;
    // The device selector exactly as requested ("auto", "cpu", "gpu",
    // "gpu:N"/"N" normalised to "gpu:N"), for echoing in `dgm i`.
    std::optional<std::string> device_selector;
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

// Parses dgm command-line arguments. `argv[0]` is the program name, exactly
// like main's argv; everything after it is parsed.
//
// Grammar: dgm <command> [archive] [items...] [options]
// Options may appear in any order and before the command. Long option names
// also work with a single dash (-overwrite is --overwrite, never -o verwrite).
// A lone `--` ends option parsing. `@listfile` is expanded only in operand
// positions (lines are always operands) and `@@name` is the literal `@name`.
[[nodiscard]] ParseResult parse(std::span<const std::string> argv);

// Appends ".v6" to archive_path when it has no extension and the file does
// not exist yet. Returns the path unchanged otherwise.
[[nodiscard]] std::string apply_auto_extension(std::string_view archive_path);

// Writes the short help text.
void print_help(std::ostream& out);

}  // namespace digamma::cli
