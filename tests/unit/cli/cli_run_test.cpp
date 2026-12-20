#include <cstddef>
#include <initializer_list>
#include <sstream>
#include <string>
#include <vector>

#include "args.hpp"
#include "run.hpp"
#include "test.hpp"

using digamma::ExitCode;
using digamma::cli::CliError;
using digamma::cli::CommandKind;
using digamma::cli::ParseError;
using digamma::cli::ParseResult;
using digamma::cli::ProgressMode;
using digamma::cli::ValidationResult;
using digamma::core::CoreError;

namespace {

ParseResult parse_args(std::initializer_list<const char*> args) {
    std::vector<std::string> argv;
    argv.reserve(args.size());
    for (const char* arg : args) {
        argv.emplace_back(arg);
    }
    return digamma::cli::parse(argv);
}

struct RunResult {
    ExitCode code;
    std::string out;
    std::string err;
};

RunResult run(std::initializer_list<const char*> args) {
    std::vector<std::string> argv;
    argv.reserve(args.size());
    for (const char* arg : args) {
        argv.emplace_back(arg);
    }
    std::ostringstream out;
    std::ostringstream err;
    const ExitCode code = digamma::cli::run_cli(argv, out, err);
    return {code, out.str(), err.str()};
}

bool contains(const std::string& text, std::string_view needle) {
    return text.find(needle) != std::string::npos;
}

}  // namespace

// --- exit codes -------------------------------------------------------------

TEST(exit_code_for_core) {
    struct Case {
        CoreError error;
        ExitCode expected;
    };
    constexpr Case cases[] = {
        {CoreError::kOk, ExitCode::kOk},
        {CoreError::kIoError, ExitCode::kFatal},
        {CoreError::kFormatError, ExitCode::kFatal},
        {CoreError::kCodecError, ExitCode::kFatal},
        {CoreError::kChecksumMismatch, ExitCode::kIntegrity},
        {CoreError::kUnsafePath, ExitCode::kFatal},
        {CoreError::kExists, ExitCode::kFatal},
        {CoreError::kDuplicateEntry, ExitCode::kFatal},
        {CoreError::kUnsupportedEntry, ExitCode::kFatal},
        {CoreError::kInvalidArgument, ExitCode::kFatal},
        {CoreError::kNotFound, ExitCode::kFatal},
        {CoreError::kTooLarge, ExitCode::kFatal},
    };
    for (const Case& item : cases) {
        REQUIRE_EQ(digamma::cli::exit_code_for(item.error), item.expected);
    }
}

TEST(exit_code_for_parse) {
    struct Case {
        ParseError error;
        ExitCode expected;
    };
    constexpr Case cases[] = {
        {ParseError::kNone, ExitCode::kOk},
        {ParseError::kUnknownCommand, ExitCode::kUsage},
        {ParseError::kUnknownOption, ExitCode::kUsage},
        {ParseError::kMissingValue, ExitCode::kUsage},
        {ParseError::kInvalidValue, ExitCode::kUsage},
        {ParseError::kListFile, ExitCode::kUsage},
        {ParseError::kNoCommand, ExitCode::kUsage},
    };
    for (const Case& item : cases) {
        REQUIRE_EQ(digamma::cli::exit_code_for(item.error), item.expected);
    }
}

TEST(exit_code_for_cli) {
    struct Case {
        CliError error;
        ExitCode expected;
    };
    constexpr Case cases[] = {
        {CliError::kNone, ExitCode::kOk},
        {CliError::kUsage, ExitCode::kUsage},
        {CliError::kPassword, ExitCode::kPassword},
        {CliError::kInterrupted, ExitCode::kInterrupted},
    };
    for (const Case& item : cases) {
        REQUIRE_EQ(digamma::cli::exit_code_for(item.error), item.expected);
    }
}

// --- machine names ----------------------------------------------------------

TEST(machine_names_core) {
    struct Case {
        CoreError error;
        const char* expected;
    };
    constexpr Case cases[] = {
        {CoreError::kOk, "ok"},
        {CoreError::kIoError, "io_error"},
        {CoreError::kFormatError, "format_error"},
        {CoreError::kCodecError, "codec_error"},
        {CoreError::kChecksumMismatch, "checksum_mismatch"},
        {CoreError::kUnsafePath, "unsafe_path"},
        {CoreError::kExists, "exists"},
        {CoreError::kDuplicateEntry, "duplicate_entry"},
        {CoreError::kUnsupportedEntry, "unsupported_entry"},
        {CoreError::kInvalidArgument, "invalid_argument"},
        {CoreError::kNotFound, "not_found"},
        {CoreError::kTooLarge, "too_large"},
    };
    for (const Case& item : cases) {
        REQUIRE_EQ(digamma::cli::machine_name(item.error), std::string_view(item.expected));
    }
}

TEST(machine_names_parse) {
    struct Case {
        ParseError error;
        const char* expected;
    };
    constexpr Case cases[] = {
        {ParseError::kNone, "ok"},
        {ParseError::kUnknownCommand, "unknown_command"},
        {ParseError::kUnknownOption, "unknown_option"},
        {ParseError::kMissingValue, "missing_value"},
        {ParseError::kInvalidValue, "invalid_value"},
        {ParseError::kListFile, "list_file"},
        {ParseError::kNoCommand, "no_command"},
    };
    for (const Case& item : cases) {
        REQUIRE_EQ(digamma::cli::machine_name(item.error), std::string_view(item.expected));
    }
}

TEST(machine_names_commands) {
    struct Case {
        CommandKind command;
        const char* expected;
    };
    constexpr Case cases[] = {
        {CommandKind::kNone, "none"},
        {CommandKind::kAdd, "add"},
        {CommandKind::kExtract, "extract"},
        {CommandKind::kExtractFlat, "extract-flat"},
        {CommandKind::kList, "list"},
        {CommandKind::kTest, "test"},
        {CommandKind::kUpdate, "update"},
        {CommandKind::kDelete, "delete"},
        {CommandKind::kInfo, "info"},
    };
    for (const Case& item : cases) {
        REQUIRE_EQ(digamma::cli::machine_name(item.command), std::string_view(item.expected));
    }
}

// --- validation -------------------------------------------------------------

TEST(validate_requires_archive) {
    const ParseResult result = parse_args({"dgm", "a"});
    REQUIRE(result.ok());
    const ValidationResult validation = digamma::cli::validate(result.args);
    REQUIRE(!validation.ok());
    REQUIRE_EQ(validation.error, ParseError::kMissingValue);
}

TEST(validate_info_needs_no_archive) {
    const ParseResult result = parse_args({"dgm", "i"});
    REQUIRE(result.ok());
    REQUIRE(digamma::cli::validate(result.args).ok());
}

TEST(validate_stdin_replaces_the_archive) {
    const ParseResult result = parse_args({"dgm", "l", "-si"});
    REQUIRE(result.ok());
    REQUIRE(digamma::cli::validate(result.args).ok());
}

TEST(validate_stdin_conflicts_with_archive_operand) {
    const ParseResult result = parse_args({"dgm", "l", "-si", "archive.v6"});
    REQUIRE(result.ok());
    const ValidationResult validation = digamma::cli::validate(result.args);
    REQUIRE(!validation.ok());
    REQUIRE_EQ(validation.error, ParseError::kInvalidValue);
}

TEST(validate_filters) {
    const ParseResult extract = parse_args({"dgm", "x", "archive.v6", "-x", "*.tmp"});
    REQUIRE(extract.ok());
    REQUIRE(digamma::cli::validate(extract.args).ok());

    const ParseResult list = parse_args({"dgm", "l", "archive.v6", "-x", "*.tmp"});
    REQUIRE(list.ok());
    const ValidationResult validation = digamma::cli::validate(list.args);
    REQUIRE(!validation.ok());
    REQUIRE_EQ(validation.error, ParseError::kInvalidValue);
}

TEST(validate_unsupported_switches) {
    struct Case {
        const char* token;
    };
    constexpr Case cases[] = {
        {"-p"},        {"-psecret"}, {"--password=x"}, {"--codec=lzma"},
        {"-mmt=4"},    {"-so"},       {"--dry-run"},
    };
    for (const Case& item : cases) {
        const ParseResult result = parse_args({"dgm", "x", "archive.v6", item.token});
        REQUIRE(result.ok());
        const ValidationResult validation = digamma::cli::validate(result.args);
        REQUIRE(!validation.ok());
        REQUIRE_EQ(validation.error, ParseError::kInvalidValue);
    }
}

TEST(validate_quiet_and_verbose_together) {
    const ParseResult result = parse_args({"dgm", "a", "archive.v6", "-q", "-v"});
    REQUIRE(result.ok());
    REQUIRE(digamma::cli::validate(result.args).ok());
}

// --- progress ---------------------------------------------------------------

TEST(resolve_progress_mode) {
    REQUIRE_EQ(digamma::cli::resolve_progress_mode(ProgressMode::kAuto, true), ProgressMode::kBar);
    REQUIRE_EQ(digamma::cli::resolve_progress_mode(ProgressMode::kAuto, false), ProgressMode::kNone);
    REQUIRE_EQ(digamma::cli::resolve_progress_mode(ProgressMode::kBar, true), ProgressMode::kBar);
    REQUIRE_EQ(digamma::cli::resolve_progress_mode(ProgressMode::kBar, false), ProgressMode::kNone);
    REQUIRE_EQ(digamma::cli::resolve_progress_mode(ProgressMode::kPlain, false), ProgressMode::kPlain);
    REQUIRE_EQ(digamma::cli::resolve_progress_mode(ProgressMode::kJson, false), ProgressMode::kJson);
    REQUIRE_EQ(digamma::cli::resolve_progress_mode(ProgressMode::kNone, true), ProgressMode::kNone);
}

// --- run_cli ----------------------------------------------------------------

TEST(run_cli_help) {
    const RunResult result = run({"dgm", "--help"});
    REQUIRE_EQ(result.code, ExitCode::kOk);
    REQUIRE(contains(result.out, "Usage:"));
    REQUIRE(result.err.empty());
}

TEST(run_cli_help_wins_over_a_parse_error) {
    const RunResult result = run({"dgm", "--help", "-z"});
    REQUIRE_EQ(result.code, ExitCode::kOk);
    REQUIRE(contains(result.out, "Usage:"));
    REQUIRE(result.err.empty());
}

TEST(run_cli_parse_error_wins_when_help_was_not_seen) {
    const RunResult result = run({"dgm", "-z", "--help"});
    REQUIRE_EQ(result.code, ExitCode::kUsage);
    REQUIRE(contains(result.err, "unknown option '-z'"));
    REQUIRE(result.out.empty());
}

TEST(run_cli_version) {
    const RunResult result = run({"dgm", "--version"});
    REQUIRE_EQ(result.code, ExitCode::kOk);
    REQUIRE(contains(result.out, "dgm "));
    REQUIRE(result.err.empty());
}

TEST(run_cli_no_arguments) {
    const RunResult result = run({"dgm"});
    REQUIRE_EQ(result.code, ExitCode::kUsage);
    REQUIRE(contains(result.err, "dgm: error: no command given"));
    REQUIRE(contains(result.err, "Usage:"));
}

TEST(run_cli_unknown_command) {
    const RunResult result = run({"dgm", "bogus"});
    REQUIRE_EQ(result.code, ExitCode::kUsage);
    REQUIRE(contains(result.err, "unknown command 'bogus'"));
}

TEST(run_cli_utf8_argument) {
    const RunResult result = run({"dgm", "кириллица"});
    REQUIRE_EQ(result.code, ExitCode::kUsage);
    REQUIRE(contains(result.err, "кириллица"));
}

TEST(run_cli_stub) {
    const RunResult result = run({"dgm", "a", "archive.v6"});
    REQUIRE_EQ(result.code, ExitCode::kFatal);
    REQUIRE(contains(result.err, "dgm: error: add: not implemented yet"));
    REQUIRE(result.out.empty());
}

TEST(run_cli_json_error) {
    const RunResult result = run({"dgm", "--json", "-z"});
    REQUIRE_EQ(result.code, ExitCode::kUsage);
    REQUIRE(contains(result.err, "\"schema\":\"dgm.error/1\""));
    REQUIRE(contains(result.err, "\"code\":\"unknown_option\""));
    REQUIRE(contains(result.err, "\"exit_code\":3"));
}

TEST(run_cli_json_stub) {
    const RunResult result = run({"dgm", "--json", "a", "archive.v6"});
    REQUIRE_EQ(result.code, ExitCode::kFatal);
    REQUIRE(contains(result.err, "\"code\":\"not_implemented\""));
    REQUIRE(contains(result.err, "\"exit_code\":2"));
}

TEST(run_cli_password_rejected) {
    const RunResult result = run({"dgm", "x", "archive.v6", "-p"});
    REQUIRE_EQ(result.code, ExitCode::kUsage);
    REQUIRE(contains(result.err, "password support not implemented yet"));
}

TEST(run_cli_stdout_rejected) {
    const RunResult result = run({"dgm", "x", "archive.v6", "-so"});
    REQUIRE_EQ(result.code, ExitCode::kUsage);
    REQUIRE(contains(result.err, "'-so' is not supported yet"));
}

TEST(run_cli_progress_json) {
    const RunResult result = run({"dgm", "a", "archive.v6", "--progress=json"});
    REQUIRE_EQ(result.code, ExitCode::kFatal);
    REQUIRE(contains(result.err, "\"schema\":\"dgm.progress/1\""));
    REQUIRE(contains(result.err, "\"event\":\"start\""));
    REQUIRE(contains(result.err, "\"event\":\"finish\""));
    REQUIRE(contains(result.err, "\"exit_code\":2"));
}
