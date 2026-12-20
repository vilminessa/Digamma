#include "run.hpp"

#include <cstddef>
#include <exception>
#include <ostream>
#include <string>
#include <string_view>

#include "digamma/version.hpp"
#include "output.hpp"

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace digamma::cli {
namespace {

struct CommandCapabilities {
    CommandKind kind;
    std::string_view name;  // canonical long name
    bool requires_archive;
    bool supports_filters;
    bool supports_password;
    bool supports_codec;
    bool supports_threads;
    bool supports_stdin;
    bool supports_stdout;
    bool supports_overwrite;
    bool supports_dry_run;
};

// What each command accepts in v1. Anything false is rejected by validate()
// with an explicit "not supported yet" error instead of being ignored.
constexpr CommandCapabilities kCapabilities[] = {
    // kind                    name            arch  filt  pass  codec thr   in    out   ow    dry
    {CommandKind::kAdd, "add", true, false, false, false, false, false, false, false, false},
    {CommandKind::kExtract, "extract", true, true, false, false, false, true, false, true, false},
    {CommandKind::kExtractFlat, "extract-flat", true, true, false, false, false, true, false, true, false},
    {CommandKind::kList, "list", true, false, false, false, false, true, false, false, false},
    {CommandKind::kTest, "test", true, false, false, false, false, true, false, false, false},
    {CommandKind::kUpdate, "update", true, false, false, false, false, false, false, false, false},
    {CommandKind::kDelete, "delete", true, false, false, false, false, false, false, false, false},
    {CommandKind::kInfo, "info", false, false, false, false, false, true, false, false, false},
};

const CommandCapabilities* find_capabilities(CommandKind kind) {
    for (const CommandCapabilities& capabilities : kCapabilities) {
        if (capabilities.kind == kind) {
            return &capabilities;
        }
    }
    return nullptr;
}

ValidationResult make_validation_error(ParseError error, std::string message) {
    ValidationResult result;
    result.error = error;
    result.message = std::move(message);
    return result;
}

}  // namespace

ExitCode exit_code_for(core::CoreError error) noexcept {
    switch (error) {
        case core::CoreError::kOk:
            return ExitCode::kOk;
        case core::CoreError::kChecksumMismatch:
            return ExitCode::kIntegrity;
        case core::CoreError::kIoError:
        case core::CoreError::kFormatError:
        case core::CoreError::kCodecError:
        case core::CoreError::kUnsafePath:
        case core::CoreError::kExists:
        case core::CoreError::kDuplicateEntry:
        case core::CoreError::kUnsupportedEntry:
        case core::CoreError::kInvalidArgument:
        case core::CoreError::kNotFound:
        case core::CoreError::kTooLarge:
            return ExitCode::kFatal;
    }
    return ExitCode::kFatal;  // a new CoreError shows up as C4062 here
}

ExitCode exit_code_for(ParseError error) noexcept {
    switch (error) {
        case ParseError::kNone:
            return ExitCode::kOk;
        case ParseError::kUnknownCommand:
        case ParseError::kUnknownOption:
        case ParseError::kMissingValue:
        case ParseError::kInvalidValue:
        case ParseError::kListFile:
        case ParseError::kNoCommand:
            return ExitCode::kUsage;
    }
    return ExitCode::kUsage;
}

ExitCode exit_code_for(CliError error) noexcept {
    switch (error) {
        case CliError::kNone:
            return ExitCode::kOk;
        case CliError::kUsage:
            return ExitCode::kUsage;
        case CliError::kPassword:
            return ExitCode::kPassword;
        case CliError::kInterrupted:
            return ExitCode::kInterrupted;
    }
    return ExitCode::kFatal;
}

std::string_view machine_name(core::CoreError error) noexcept {
    switch (error) {
        case core::CoreError::kOk:
            return "ok";
        case core::CoreError::kIoError:
            return "io_error";
        case core::CoreError::kFormatError:
            return "format_error";
        case core::CoreError::kCodecError:
            return "codec_error";
        case core::CoreError::kChecksumMismatch:
            return "checksum_mismatch";
        case core::CoreError::kUnsafePath:
            return "unsafe_path";
        case core::CoreError::kExists:
            return "exists";
        case core::CoreError::kDuplicateEntry:
            return "duplicate_entry";
        case core::CoreError::kUnsupportedEntry:
            return "unsupported_entry";
        case core::CoreError::kInvalidArgument:
            return "invalid_argument";
        case core::CoreError::kNotFound:
            return "not_found";
        case core::CoreError::kTooLarge:
            return "too_large";
    }
    return "unknown";
}

std::string_view machine_name(ParseError error) noexcept {
    switch (error) {
        case ParseError::kNone:
            return "ok";
        case ParseError::kUnknownCommand:
            return "unknown_command";
        case ParseError::kUnknownOption:
            return "unknown_option";
        case ParseError::kMissingValue:
            return "missing_value";
        case ParseError::kInvalidValue:
            return "invalid_value";
        case ParseError::kListFile:
            return "list_file";
        case ParseError::kNoCommand:
            return "no_command";
    }
    return "unknown";
}

std::string_view machine_name(CliError error) noexcept {
    switch (error) {
        case CliError::kNone:
            return "ok";
        case CliError::kUsage:
            return "usage";
        case CliError::kPassword:
            return "password";
        case CliError::kInterrupted:
            return "interrupted";
    }
    return "unknown";
}

std::string_view machine_name(CommandKind command) noexcept {
    switch (command) {
        case CommandKind::kNone:
            return "none";
        case CommandKind::kAdd:
            return "add";
        case CommandKind::kExtract:
            return "extract";
        case CommandKind::kExtractFlat:
            return "extract-flat";
        case CommandKind::kList:
            return "list";
        case CommandKind::kTest:
            return "test";
        case CommandKind::kUpdate:
            return "update";
        case CommandKind::kDelete:
            return "delete";
        case CommandKind::kInfo:
            return "info";
    }
    return "unknown";
}

ValidationResult validate(const ParsedArgs& args) {
    if (args.command == CommandKind::kNone) {
        return make_validation_error(ParseError::kNoCommand, "no command given");
    }

    const CommandCapabilities* capabilities = find_capabilities(args.command);
    if (capabilities == nullptr) {
        return make_validation_error(ParseError::kInvalidValue, "unknown command");
    }

    const Options& options = args.options;
    const std::string command(capabilities->name);

    if (capabilities->requires_archive && args.operands.empty() && !options.stdin_data) {
        return make_validation_error(ParseError::kMissingValue,
                                     "command '" + command + "' requires an archive path");
    }
    if (options.stdin_data && !args.operands.empty()) {
        return make_validation_error(ParseError::kInvalidValue,
                                     "option '-si' cannot be combined with an archive operand");
    }
    if ((!options.excludes.empty() || !options.includes.empty()) && !capabilities->supports_filters) {
        return make_validation_error(ParseError::kInvalidValue,
                                     "filters (-x/-i) are not supported by command '" + command + "'");
    }
    if (options.password.has_value() && !capabilities->supports_password) {
        return make_validation_error(ParseError::kInvalidValue, "password support not implemented yet");
    }
    if (options.codec.has_value() && !capabilities->supports_codec) {
        return make_validation_error(ParseError::kInvalidValue, "option '--codec' is not supported yet");
    }
    if (options.threads.has_value() && !capabilities->supports_threads) {
        return make_validation_error(
            ParseError::kInvalidValue,
            "option '-mmt=N' is not supported yet (v1 is single-threaded)");
    }
    if (options.stdout_output && !capabilities->supports_stdout) {
        return make_validation_error(ParseError::kInvalidValue, "option '-so' is not supported yet");
    }
    if (options.stdin_data && !capabilities->supports_stdin) {
        return make_validation_error(ParseError::kInvalidValue, "option '-si' is not supported yet");
    }
    if (options.dry_run && !capabilities->supports_dry_run) {
        return make_validation_error(ParseError::kInvalidValue, "option '--dry-run' is not supported yet");
    }
    return {};
}

bool is_tty(int fd) noexcept {
#ifdef _WIN32
    return ::_isatty(fd) != 0;
#else
    return ::isatty(fd) != 0;
#endif
}

ProgressMode resolve_progress_mode(ProgressMode requested, bool stderr_is_tty) noexcept {
    switch (requested) {
        case ProgressMode::kAuto:
            return stderr_is_tty ? ProgressMode::kBar : ProgressMode::kNone;
        case ProgressMode::kBar:
            return stderr_is_tty ? ProgressMode::kBar : ProgressMode::kNone;
        case ProgressMode::kPlain:
        case ProgressMode::kNone:
        case ProgressMode::kJson:
            return requested;
    }
    return requested;
}

void write_progress_event(std::ostream& err, std::string_view event, CommandKind command,
                          std::optional<ExitCode> exit_code) {
    JsonWriter writer;
    writer.begin_object();
    writer.key("schema").value(schema_id("progress"));
    writer.key("event").value(event);
    writer.key("command").value(machine_name(command));
    if (exit_code.has_value()) {
        writer.key("exit_code").value(to_int(*exit_code));
    }
    writer.end_object();
    err << writer.str() << '\n';
}

void write_error(std::ostream& err, bool json, std::string_view code, std::string_view message,
                 ExitCode exit_code) {
    if (!json) {
        err << kErrorPrefix << message << '\n';
        return;
    }

    JsonWriter writer;
    writer.begin_object();
    writer.key("schema").value(schema_id("error"));
    writer.key("code").value(code);
    writer.key("message").value(message);
    writer.key("exit_code").value(to_int(exit_code));
    writer.end_object();
    err << writer.str() << '\n';
}

ExitCode run_cli(std::span<const std::string> argv, std::ostream& out, std::ostream& err) {
    try {
        const ParseResult parsed = parse(argv);

        // A parse error wins over everything except an explicit --help that
        // was already parsed.
        if (!parsed.ok() && !parsed.args.show_help) {
            write_error(err, parsed.args.options.json, machine_name(parsed.error), parsed.message,
                        exit_code_for(parsed.error));
            return exit_code_for(parsed.error);
        }
        if (parsed.args.show_help) {
            print_help(out);
            return ExitCode::kOk;
        }
        if (parsed.args.show_version) {
            out << "dgm " << kVersion << " (" << kProjectName << ")\n";
            return ExitCode::kOk;
        }

        const ValidationResult validation = validate(parsed.args);
        if (!validation.ok()) {
            write_error(err, parsed.args.options.json, machine_name(validation.error),
                        validation.message, exit_code_for(validation.error));
            if (validation.error == ParseError::kNoCommand) {
                print_help(err);
            }
            return exit_code_for(validation.error);
        }

        const ProgressMode progress =
            resolve_progress_mode(parsed.args.options.progress, is_tty(2));
        if (progress == ProgressMode::kJson) {
            write_progress_event(err, "start", parsed.args.command);
        }

        // Every command is still a stub; the core gets wired in next.
        const ExitCode code = ExitCode::kFatal;
        write_error(err, parsed.args.options.json, "not_implemented",
                    std::string(machine_name(parsed.args.command)) + ": not implemented yet", code);

        if (progress == ProgressMode::kJson) {
            write_progress_event(err, "finish", parsed.args.command, code);
        }
        return code;
    } catch (const std::exception& error) {
        write_error(err, false, "internal_error", error.what(), ExitCode::kFatal);
        return ExitCode::kFatal;
    } catch (...) {
        write_error(err, false, "internal_error", "unexpected failure", ExitCode::kFatal);
        return ExitCode::kFatal;
    }
}

}  // namespace digamma::cli
