#pragma once

#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "args.hpp"
#include "digamma/core/errors.hpp"
#include "digamma/core/progress.hpp"
#include "digamma/status.hpp"

namespace digamma::cli {

// CLI-level failures that are neither argument errors nor core errors.
enum class CliError {
    kNone,
    kUsage,
    kPassword,
    kInterrupted,
};

struct ValidationResult {
    ParseError error = ParseError::kNone;
    std::string message;

    [[nodiscard]] bool ok() const noexcept {
        return error == ParseError::kNone;
    }
};

// Exit code mapping (see docs/CLI.md):
//   core: ok 0, checksum mismatch 5, interrupted 130, every other failure 2
//   parse/validation: usage 3
//   cli: usage 3, password 4, interrupted 130
[[nodiscard]] ExitCode exit_code_for(core::CoreError error) noexcept;
[[nodiscard]] ExitCode exit_code_for(ParseError error) noexcept;
[[nodiscard]] ExitCode exit_code_for(CliError error) noexcept;

// Stable machine names used in JSON documents ("io_error", "usage", ...).
[[nodiscard]] std::string_view machine_name(core::CoreError error) noexcept;
[[nodiscard]] std::string_view machine_name(ParseError error) noexcept;
[[nodiscard]] std::string_view machine_name(CliError error) noexcept;
[[nodiscard]] std::string_view machine_name(CommandKind command) noexcept;

// Checks the parsed arguments against the per-command capability table:
// archive requirements, filters, and switches that v1 does not support yet.
[[nodiscard]] ValidationResult validate(const ParsedArgs& args);

// True when the file descriptor refers to a terminal.
[[nodiscard]] bool is_tty(int fd) noexcept;

// Resolves `auto` (bar on a tty, none otherwise) and downgrades an explicit
// `bar` when stderr is not a terminal.
[[nodiscard]] ProgressMode resolve_progress_mode(ProgressMode requested, bool stderr_is_tty) noexcept;

// Maps one answer of the one-shot overwrite prompt to a mode. Accepts
// y/yes, n/no, a/all, s/skip and r/rename (case-insensitive, trimmed).
[[nodiscard]] std::optional<OverwriteMode> parse_overwrite_answer(std::string_view answer);

// Resolves OverwriteMode::kAsk: asks on `err` and reads `in` when interactive,
// otherwise returns a usage error telling the user to pass -y/--overwrite.
[[nodiscard]] ValidationResult resolve_ask_overwrite(OverwriteMode& mode, bool interactive, std::istream& in,
                                                     std::ostream& err);

// One NDJSON progress event on stderr (dgm.progress/1).
void write_progress_event(std::ostream& err, std::string_view event, CommandKind command,
                          std::optional<ExitCode> exit_code = std::nullopt);
void write_progress_event(std::ostream& err, CommandKind command, const core::ProgressEvent& event);

// Writes "dgm: error: message" or, with json, the dgm.error/1 document.
void write_error(std::ostream& err, bool json, std::string_view code, std::string_view message,
                 ExitCode exit_code);

// Runs one dgm invocation: parse, validate, dispatch. `argv` includes the
// program name at position 0. All output goes through the given streams, so
// tests never have to start a process. The three-stream form reads prompts
// from std::cin.
[[nodiscard]] ExitCode run_cli(std::span<const std::string> argv, std::ostream& out, std::ostream& err);
[[nodiscard]] ExitCode run_cli(std::span<const std::string> argv, std::istream& in, std::ostream& out,
                               std::ostream& err);

}  // namespace digamma::cli
