#include "args.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <ostream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "digamma/core/writer.hpp"
#include "digamma/fs/path.hpp"
#include "digamma/version.hpp"

namespace digamma::cli {
namespace {

struct CommandSpec {
    CommandKind kind;
    std::string_view name;   // short form, e.g. "a"
    std::string_view alias;  // long form, e.g. "add"
    std::string_view summary;
    bool implemented;        // false: the command is parsed but not implemented yet
};

// Table of commands. Adding a command means adding a row here and a value to
// CommandKind; parsing and help output pick it up automatically.
constexpr CommandSpec kCommands[] = {
    {CommandKind::kAdd, "a", "add", "add files to the archive", true},
    {CommandKind::kExtract, "x", "extract", "extract files with full paths", true},
    {CommandKind::kExtractFlat, "e", "extract-flat", "extract files without paths", true},
    {CommandKind::kList, "l", "list", "list archive contents", true},
    {CommandKind::kTest, "t", "test", "test archive integrity", true},
    {CommandKind::kUpdate, "u", "update", "update files in the archive", false},
    {CommandKind::kDelete, "d", "delete", "delete files from the archive", false},
    {CommandKind::kInfo, "i", "info", "show archive information", true},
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

// SIZE: decimal digits plus an optional binary suffix K/M/G (1024, 1024^2,
// 1024^3). Without a suffix the value is multiplied by `default_multiplier`:
// MiB for memory limits, 1 for byte counts such as --block-alignment.
bool parse_size(std::string_view text, std::uint64_t& bytes,
                std::uint64_t default_multiplier = 1024ull * 1024ull) {
    if (text.empty()) {
        return false;
    }

    std::uint64_t value = 0;
    std::size_t digits = 0;
    while (digits < text.size() && text[digits] >= '0' && text[digits] <= '9') {
        const auto digit = static_cast<std::uint64_t>(text[digits] - '0');
        if (value > (UINT64_MAX - digit) / 10) {
            return false;  // overflow
        }
        value = value * 10 + digit;
        ++digits;
    }
    if (digits == 0) {
        return false;
    }

    std::uint64_t multiplier = default_multiplier;
    if (digits < text.size()) {
        if (digits + 1 != text.size()) {
            return false;  // trailing garbage, including '%'
        }
        switch (text[digits]) {
            case 'k':
            case 'K':
                multiplier = 1024ull;
                break;
            case 'm':
            case 'M':
                multiplier = 1024ull * 1024ull;
                break;
            case 'g':
            case 'G':
                multiplier = 1024ull * 1024ull * 1024ull;
                break;
            default:
                return false;
        }
    }

    if (value > UINT64_MAX / multiplier) {
        return false;
    }
    bytes = value * multiplier;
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

// Builds the error result from the state parsed so far, so flags seen before
// the error (--help, --json) are not lost.
ParseResult fail(ParseResult& result, ParseError error, std::string message) {
    result.error = error;
    result.message = std::move(message);
    return std::move(result);
}

// The program speaks UTF-8 internally, but std::filesystem and the CRT want
// the native encoding, which is UTF-16 on Windows.
std::filesystem::path native_path(std::string_view utf8) {
#ifdef _WIN32
    return std::filesystem::path(digamma::fs::utf8_to_wide(utf8));
#else
    return std::filesystem::path(std::string(utf8));
#endif
}

bool read_list_file(std::string_view path, std::vector<std::string>& lines, std::string& error) {
    std::ifstream stream(native_path(path), std::ios::binary);
    if (!stream) {
        error = "cannot open list file '" + std::string(path) + "'";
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

enum class OptionId {
    kHelp,
    kVersion,
    kQuiet,
    kVerbose,
    kJson,
    kYes,
    kDryRun,
    kNoAutoExt,
    kPassword,
    kOverwrite,
    kProgress,
    kThreads,
    kCodec,
    kExclude,
    kInclude,
    kStdin,
    kStdout,
    kDisableProgress,
    kMultithread,
    kOutputDir,
    kLevel,
    kStrictChecksums,
    kMaxDecodeMemory,
    kBlockAlignment,
    kBlockSize,
    kDevice,
    kNoCpuFallback,
    kCpuFallback,
    kGpuMaxMemory,
};

enum class ValueKind {
    kNone,      // a plain switch
    kRequired,  // the option needs a value
    kOptional,  // the value may be omitted (-p, -mmt)
};

// How a value can be attached to the option name.
enum ValueStyle : unsigned {
    kStyleSeparate = 1u << 0,  // -o DIR, -x PAT, --exclude PAT
    kStyleEquals = 1u << 1,    // -mx=9, --threads=4
    kStyleBang = 1u << 2,      // -x!PAT, -i!PAT
    kStyleAttached = 1u << 3,  // -oDIR, -mx9, -pPASS (one leading '=' is dropped)
};

struct OptionSpec {
    std::string_view name;  // canonical spelling, starts with '-'
    OptionId id;
    ValueKind value;
    unsigned styles;        // bitmask of ValueStyle
};

// One row per accepted spelling. Matching is exact-name first, then
// name+separator; no option ever greedily swallows the rest of another name.
constexpr OptionSpec kOptions[] = {
    {"--help", OptionId::kHelp, ValueKind::kNone, 0},
    {"-h", OptionId::kHelp, ValueKind::kNone, 0},
    {"--version", OptionId::kVersion, ValueKind::kNone, 0},
    {"--quiet", OptionId::kQuiet, ValueKind::kNone, 0},
    {"-q", OptionId::kQuiet, ValueKind::kNone, 0},
    {"--verbose", OptionId::kVerbose, ValueKind::kNone, 0},
    {"-v", OptionId::kVerbose, ValueKind::kNone, 0},
    {"--json", OptionId::kJson, ValueKind::kNone, 0},
    {"--yes", OptionId::kYes, ValueKind::kNone, 0},
    {"-y", OptionId::kYes, ValueKind::kNone, 0},
    {"--dry-run", OptionId::kDryRun, ValueKind::kNone, 0},
    {"--no-auto-ext", OptionId::kNoAutoExt, ValueKind::kNone, 0},
    {"--strict-checksums", OptionId::kStrictChecksums, ValueKind::kNone, 0},
    {"--max-decode-memory", OptionId::kMaxDecodeMemory, ValueKind::kRequired, kStyleEquals},
    {"--block-alignment", OptionId::kBlockAlignment, ValueKind::kRequired, kStyleEquals},
    {"--block-size", OptionId::kBlockSize, ValueKind::kRequired, kStyleEquals},
    {"--device", OptionId::kDevice, ValueKind::kRequired, kStyleEquals},
    {"--no-cpu-fallback", OptionId::kNoCpuFallback, ValueKind::kNone, 0},
    {"--cpu-fallback", OptionId::kCpuFallback, ValueKind::kNone, 0},
    {"--gpu-max-memory", OptionId::kGpuMaxMemory, ValueKind::kRequired, kStyleEquals},
    {"--password", OptionId::kPassword, ValueKind::kOptional, kStyleEquals},
    {"--overwrite", OptionId::kOverwrite, ValueKind::kRequired, kStyleEquals},
    {"--progress", OptionId::kProgress, ValueKind::kRequired, kStyleEquals},
    {"--threads", OptionId::kThreads, ValueKind::kRequired, kStyleEquals},
    {"--codec", OptionId::kCodec, ValueKind::kRequired, kStyleEquals},
    {"--exclude", OptionId::kExclude, ValueKind::kRequired, kStyleSeparate | kStyleEquals},
    {"--include", OptionId::kInclude, ValueKind::kRequired, kStyleSeparate | kStyleEquals},
    {"-si", OptionId::kStdin, ValueKind::kNone, 0},
    {"-so", OptionId::kStdout, ValueKind::kNone, 0},
    {"-bd", OptionId::kDisableProgress, ValueKind::kNone, 0},
    {"-mmt", OptionId::kMultithread, ValueKind::kOptional, kStyleEquals},
    {"-o", OptionId::kOutputDir, ValueKind::kRequired, kStyleSeparate | kStyleAttached},
    {"-mx", OptionId::kLevel, ValueKind::kRequired, kStyleEquals | kStyleAttached},
    {"-x", OptionId::kExclude, ValueKind::kRequired, kStyleSeparate | kStyleBang | kStyleEquals},
    {"-i", OptionId::kInclude, ValueKind::kRequired, kStyleSeparate | kStyleBang | kStyleEquals},
    {"-p", OptionId::kPassword, ValueKind::kOptional, kStyleAttached},
};

bool is_long_option_name(std::string_view name) {
    for (const OptionSpec& spec : kOptions) {
        if (starts_with(spec.name, "--") && spec.name.substr(2) == name) {
            return true;
        }
    }
    return false;
}

// Turns "-overwrite=skip" into "--overwrite=skip" so single-dash long names
// can never be misread as "-o verwrite". Short options are unaffected.
std::string_view normalize_long_alias(std::string_view token, std::string& storage) {
    if (token.size() < 2 || token.front() != '-' || token[1] == '-') {
        return token;
    }
    const std::size_t separator = token.find_first_of("=!");
    const std::string_view name =
        separator == std::string_view::npos ? token.substr(1) : token.substr(1, separator - 1);
    if (!is_long_option_name(name)) {
        return token;
    }
    storage.assign("--");
    storage.append(token.substr(1));
    return storage;
}

struct OptionMatch {
    const OptionSpec* spec = nullptr;
    std::string_view value;
    bool has_value = false;
};

OptionMatch match_option(std::string_view token) {
    for (const OptionSpec& spec : kOptions) {
        if (token == spec.name) {
            return {&spec, {}, false};
        }
    }
    for (const OptionSpec& spec : kOptions) {
        if ((spec.styles & kStyleEquals) != 0 && token.size() > spec.name.size() &&
            starts_with(token, spec.name) && token[spec.name.size()] == '=') {
            return {&spec, token.substr(spec.name.size() + 1), true};
        }
    }
    for (const OptionSpec& spec : kOptions) {
        if ((spec.styles & kStyleBang) != 0 && token.size() > spec.name.size() &&
            starts_with(token, spec.name) && token[spec.name.size()] == '!') {
            return {&spec, token.substr(spec.name.size() + 1), true};
        }
    }
    for (const OptionSpec& spec : kOptions) {
        if ((spec.styles & kStyleAttached) != 0 && token.size() > spec.name.size() &&
            starts_with(token, spec.name)) {
            std::string_view value = token.substr(spec.name.size());
            if (value.front() == '=') {
                value.remove_prefix(1);
            }
            return {&spec, value, true};
        }
    }
    return {};
}

}  // namespace

ParseResult parse(std::span<const std::string> argv) {
    ParseResult result;
    Options& options = result.args.options;

    bool options_ended = false;
    std::string alias_storage;

    for (std::size_t index = 0; index < argv.size(); ++index) {
        if (index == 0) {
            continue;  // program name
        }
        const std::string& stored = argv[index];
        std::string_view token = stored;

        if (!options_ended && token == "--") {
            options_ended = true;
            continue;
        }

        if (!options_ended && !token.empty() && token.front() == '-') {
            token = normalize_long_alias(token, alias_storage);
            const OptionMatch match = match_option(token);
            if (match.spec == nullptr) {
                return fail(result, ParseError::kUnknownOption, "unknown option '" + stored + "'");
            }
            const OptionSpec& spec = *match.spec;

            std::string_view value = match.value;
            bool has_value = match.has_value;
            if (spec.value == ValueKind::kRequired && !has_value) {
                if ((spec.styles & kStyleSeparate) == 0 || index + 1 >= argv.size()) {
                    return fail(result, ParseError::kMissingValue,
                        "option '" + std::string(spec.name) + "' requires a value");
                }
                value = argv[++index];
                has_value = true;
            }

            switch (spec.id) {
                case OptionId::kHelp:
                    result.args.show_help = true;
                    break;
                case OptionId::kVersion:
                    result.args.show_version = true;
                    break;
                case OptionId::kQuiet:
                    ++options.quiet;
                    break;
                case OptionId::kVerbose:
                    ++options.verbose;
                    break;
                case OptionId::kJson:
                    options.json = true;
                    break;
                case OptionId::kYes:
                    options.overwrite = OverwriteMode::kAll;
                    break;
                case OptionId::kDryRun:
                    options.dry_run = true;
                    break;
                case OptionId::kNoAutoExt:
                    options.no_auto_extension = true;
                    break;
                case OptionId::kStrictChecksums:
                    options.strict_checksums = true;
                    break;
                case OptionId::kMaxDecodeMemory: {
                    std::uint64_t bytes = 0;
                    if (!parse_size(value, bytes) || bytes == 0) {
                        return fail(result, ParseError::kInvalidValue,
                            "invalid memory limit '" + std::string(value) +
                                "' (expected SIZE with an optional K/M/G suffix; "
                                "no suffix means MiB)");
                    }
                    options.max_decode_memory = bytes;
                    break;
                }
                case OptionId::kBlockAlignment: {
                    std::uint64_t bytes = 0;
                    if (!parse_size(value, bytes, 1) || bytes > UINT32_MAX ||
                        !format::is_valid_block_alignment(static_cast<std::uint32_t>(bytes))) {
                        return fail(result, ParseError::kInvalidValue,
                            "invalid block alignment '" + std::string(value) +
                                "' (expected 512, 4096 or 65536 bytes)");
                    }
                    options.block_alignment = static_cast<std::uint32_t>(bytes);
                    break;
                }
                case OptionId::kBlockSize: {
                    std::uint64_t bytes = 0;
                    if (!parse_size(value, bytes, 1) || bytes > UINT32_MAX ||
                        bytes < format::kMinDefaultBlockSize ||
                        bytes > format::kMaxDefaultBlockSize || bytes % 4096 != 0) {
                        return fail(result, ParseError::kInvalidValue,
                            "invalid block size '" + std::string(value) +
                                "' (expected 256K..256M bytes, a multiple of 4096)");
                    }
                    options.block_size = static_cast<std::uint32_t>(bytes);
                    break;
                }
                case OptionId::kDevice: {
                    core::ResourceLimits& resources = options.resources;
                    options.resources_requested = true;
                    if (value == "auto") {
                        resources.device.reset();
                        options.device_selector = "auto";
                    } else if (value == "cpu") {
                        resources.device = -1;
                        options.device_selector = "cpu";
                    } else if (value == "gpu") {
                        resources.device.reset();
                        resources.allow_cpu_fallback = false;
                        options.device_selector = "gpu";
                    } else {
                        std::string_view text = value;
                        if (starts_with(text, "gpu:")) {
                            text.remove_prefix(4);
                        }
                        int device = 0;
                        if (!parse_count(text, device)) {
                            return fail(result, ParseError::kInvalidValue,
                                "invalid device '" + std::string(value) +
                                    "' (expected auto, cpu, gpu, gpu:N or N)");
                        }
                        resources.device = device;
                        resources.allow_cpu_fallback = false;
                        options.device_selector = "gpu:" + std::to_string(device);
                    }
                    break;
                }
                case OptionId::kNoCpuFallback:
                    options.resources.allow_cpu_fallback = false;
                    options.resources_requested = true;
                    break;
                case OptionId::kCpuFallback:
                    options.resources.allow_cpu_fallback = true;
                    options.resources_requested = true;
                    break;
                case OptionId::kGpuMaxMemory:
                    options.resources_requested = true;
                    if (!value.empty() && value.back() == '%') {
                        return fail(result, ParseError::kInvalidValue,
                            "percentage memory limits are not supported, use an absolute size "
                            "such as 4G");
                    }
                    {
                        std::uint64_t bytes = 0;
                        if (!parse_size(value, bytes) || bytes == 0) {
                            return fail(result, ParseError::kInvalidValue,
                                "invalid memory limit '" + std::string(value) +
                                    "' (expected SIZE with an optional K/M/G suffix; "
                                    "no suffix means MiB)");
                        }
                        options.resources.vram_bytes = bytes;
                    }
                    break;
                case OptionId::kStdin:
                    options.stdin_data = true;
                    break;
                case OptionId::kStdout:
                    options.stdout_output = true;
                    break;
                case OptionId::kDisableProgress:
                    options.progress = ProgressMode::kNone;
                    break;
                case OptionId::kOutputDir:
                    if (value.empty()) {
                        return fail(result, ParseError::kMissingValue, "option '-o' requires a directory");
                    }
                    options.output_dir = std::string(value);
                    break;
                case OptionId::kLevel: {
                    int level = 0;
                    if (!parse_level(value, level)) {
                        return fail(result, ParseError::kInvalidValue,
                            "invalid compression level '" + std::string(value) + "' (expected 0..9)");
                    }
                    options.level = level;
                    break;
                }
                case OptionId::kExclude:
                case OptionId::kInclude: {
                    if (value.empty()) {
                        return fail(result, ParseError::kInvalidValue,
                            "option '" + std::string(spec.name) + "' requires a non-empty pattern");
                    }
                    if (spec.id == OptionId::kExclude) {
                        options.excludes.emplace_back(value);
                    } else {
                        options.includes.emplace_back(value);
                    }
                    break;
                }
                case OptionId::kPassword:
                    options.password = has_value ? std::string(value) : std::string();
                    break;
                case OptionId::kOverwrite: {
                    const std::optional<OverwriteMode> mode = parse_overwrite(value);
                    if (!mode.has_value()) {
                        return fail(result, ParseError::kInvalidValue,
                            "invalid overwrite mode '" + std::string(value) +
                                "' (expected all, skip, rename, rename-new, none or ask)");
                    }
                    options.overwrite = *mode;
                    break;
                }
                case OptionId::kProgress: {
                    const std::optional<ProgressMode> mode = parse_progress(value);
                    if (!mode.has_value()) {
                        return fail(result, ParseError::kInvalidValue,
                            "invalid progress mode '" + std::string(value) +
                                "' (expected auto, bar, plain, none or json)");
                    }
                    options.progress = *mode;
                    break;
                }
                case OptionId::kThreads:
                case OptionId::kMultithread: {
                    if (!has_value) {
                        options.multithread = true;
                        options.threads.reset();  // automatic
                        break;
                    }
                    int threads = 0;
                    if (!parse_count(value, threads) || threads < 1) {
                        return fail(result, ParseError::kInvalidValue,
                            "invalid thread count '" + std::string(value) + "'");
                    }
                    options.multithread = true;
                    options.threads = threads;
                    break;
                }
                case OptionId::kCodec:
                    if (value.empty()) {
                        return fail(result, ParseError::kInvalidValue, "option '--codec' requires a name");
                    }
                    options.codec = std::string(value);
                    break;
            }
            continue;
        }

        // Positional token.
        if (result.args.command == CommandKind::kNone) {
            // h/help are commands only in command position: "dgm a help"
            // treats "help" as an ordinary operand. `--` only ends option
            // parsing, so "dgm -- h" is still the help command.
            if (token == "h" || token == "help") {
                result.args.show_help = true;
                continue;
            }
            const CommandSpec* spec = find_command(token);
            if (spec == nullptr) {
                return fail(result, ParseError::kUnknownCommand, "unknown command '" + stored + "'");
            }
            result.args.command = spec->kind;
            result.args.command_name = stored;
            continue;
        }

        // Operand position: @listfile expansion, but never after `--`.
        if (!options_ended && starts_with(token, "@@")) {
            result.args.operands.emplace_back(token.substr(1));  // escaped literal
            continue;
        }
        if (!options_ended && starts_with(token, "@")) {
            std::vector<std::string> lines;
            std::string error;
            if (!read_list_file(token.substr(1), lines, error)) {
                return fail(result, ParseError::kListFile, std::move(error));
            }
            for (std::string& line : lines) {
                result.args.operands.push_back(std::move(line));
            }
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

    const std::filesystem::path path = native_path(archive_path);
    if (path.has_extension()) {
        return std::string(archive_path);
    }

    std::error_code error;
    if (std::filesystem::exists(path, error)) {
        return std::string(archive_path);
    }

    std::string extended(archive_path);
    extended += ".v6";
    return extended;
}

void print_help(std::ostream& out) {
    out << "dgm " << kVersion << " (" << kProjectName << ") - archive tool\n\n";
    out << "Usage:\n";
    out << "  dgm <command> [<archive>] [<items>...] [<switches>...]\n";
    out << "  dgm i [<switches>...]        show archive information\n";
    out << "  dgm h                       show this help\n\n";
    out << "Commands:\n";
    for (const CommandSpec& spec : kCommands) {
        std::ostringstream label;
        label << spec.name << ", " << spec.alias;
        out << "  " << std::left << std::setw(18) << label.str() << spec.summary;
        if (!spec.implemented) {
            out << " (not implemented yet)";
        }
        out << '\n';
    }
    out << "\nSwitches:\n";
    out << "  -o DIR, -oDIR     set output directory\n";
    out << "  -mx=N, -mxN       set compression level: 0=store, 1..5=fast, 6..9=max\n";
    out << "  -si               read the archive from stdin (not supported yet)\n";
    out << "  -so               write extracted data to stdout (not supported yet)\n";
    out << "  -mmt[=N]          use N threads for add and extract (no N: automatic)\n";
    out << "  --threads=N       use N threads for add\n";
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
    out << "  --dry-run         show what would be done (not supported yet)\n";
    out << "  --codec=NAME      compression codec for add: " << core::codec_name_list()
        << " (default dglz2, id 0x11)\n";
    out << "  -p[PASS]          set a password (not supported yet)\n";
    out << "  --password[=PASS] set a password (not supported yet)\n";
    out << "  --no-auto-ext     do not append .v6 to the archive name\n";
    out << "  --strict-checksums  fail on checksums this build cannot verify (x, e, t)\n";
    out << "  --max-decode-memory=SIZE  cap the peak memory of decoding a block (K/M/G, no suffix = MiB)\n";
    out << "  --block-alignment=SIZE  align blocks to 512, 4096 (default) or 65536 bytes (a)\n";
    out << "  --block-size=SIZE  solid block size for add: 256K..256M, multiple of 4096 (default 4M)\n";
    out << "  --device=SPEC     auto, cpu, gpu, gpu:N or N\n";
    out << "  --cpu-fallback    allow falling back to the CPU (default)\n";
    out << "  --no-cpu-fallback forbid the CPU fallback\n";
    out << "  --gpu-max-memory=SIZE  GPU memory limit (K/M/G, no suffix = MiB)\n";
    out << "  --                end of switches\n";
    out << "  -h, --help        show this help\n";
    out << "  --version         show version\n\n";
    out << "Extra operands after the archive are include patterns for x, e and l.\n";
    out << "Long names also work with a single dash (-overwrite=skip).\n";
    out << "Archives use the .v6 extension.\n";
}

}  // namespace digamma::cli
