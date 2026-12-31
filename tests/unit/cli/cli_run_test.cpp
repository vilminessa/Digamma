#include <cstddef>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "../fs/temp_dir.hpp"
#include "args.hpp"
#include "run.hpp"
#include "test.hpp"

using digamma::ExitCode;
using digamma::cli::CliError;
using digamma::cli::CommandKind;
using digamma::cli::OverwriteMode;
using digamma::cli::ParseError;
using digamma::cli::ParseResult;
using digamma::cli::ProgressMode;
using digamma::cli::ValidationResult;
using digamma::core::CoreError;
using digamma::test::TempDir;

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

RunResult run_with_input(std::string_view input, std::initializer_list<const char*> args) {
    std::vector<std::string> argv;
    argv.reserve(args.size());
    for (const char* arg : args) {
        argv.emplace_back(arg);
    }
    std::istringstream in{std::string(input)};
    std::ostringstream out;
    std::ostringstream err;
    const ExitCode code = digamma::cli::run_cli(argv, in, out, err);
    return {code, out.str(), err.str()};
}

RunResult run(std::initializer_list<const char*> args) {
    return run_with_input("", args);
}

bool contains(const std::string& text, std::string_view needle) {
    return text.find(needle) != std::string::npos;
}

std::string read_file(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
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
        {CoreError::kInterrupted, ExitCode::kInterrupted},
        {CoreError::kOutOfMemory, ExitCode::kFatal},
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
        {CoreError::kInterrupted, "interrupted"},
        {CoreError::kOutOfMemory, "out_of_memory"},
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

TEST(validate_add_requires_an_item) {
    const ParseResult result = parse_args({"dgm", "a", "archive.v6"});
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

TEST(validate_stdin_is_rejected) {
    const ParseResult without_archive = parse_args({"dgm", "l", "-si"});
    REQUIRE(without_archive.ok());
    const ValidationResult first = digamma::cli::validate(without_archive.args);
    REQUIRE(!first.ok());
    REQUIRE_EQ(first.error, ParseError::kInvalidValue);

    const ParseResult with_archive = parse_args({"dgm", "l", "archive.v6", "-si"});
    REQUIRE(with_archive.ok());
    const ValidationResult second = digamma::cli::validate(with_archive.args);
    REQUIRE(!second.ok());
    REQUIRE_EQ(second.error, ParseError::kInvalidValue);
}

TEST(validate_filters) {
    const ParseResult extract = parse_args({"dgm", "x", "archive.v6", "-x", "*.tmp"});
    REQUIRE(extract.ok());
    REQUIRE(digamma::cli::validate(extract.args).ok());

    const ParseResult list = parse_args({"dgm", "l", "archive.v6", "-x", "*.tmp"});
    REQUIRE(list.ok());
    REQUIRE(digamma::cli::validate(list.args).ok());

    const ParseResult add = parse_args({"dgm", "a", "archive.v6", "file.txt", "-x", "*.tmp"});
    REQUIRE(add.ok());
    const ValidationResult validation = digamma::cli::validate(add.args);
    REQUIRE(!validation.ok());
    REQUIRE_EQ(validation.error, ParseError::kInvalidValue);
}

TEST(validate_unsupported_switches) {
    const char* const cases[] = {
        "-p", "-psecret", "--password=x", "--codec=lzma", "-so", "--dry-run", "-si",
    };
    for (const char* token : cases) {
        const ParseResult result = parse_args({"dgm", "x", "archive.v6", token});
        REQUIRE(result.ok());
        const ValidationResult validation = digamma::cli::validate(result.args);
        REQUIRE(!validation.ok());
        REQUIRE_EQ(validation.error, ParseError::kInvalidValue);
    }
}

TEST(validate_threads) {
    const ParseResult add = parse_args({"dgm", "a", "archive.v6", "file.txt", "-mmt=4"});
    REQUIRE(add.ok());
    REQUIRE(digamma::cli::validate(add.args).ok());

    const ParseResult list = parse_args({"dgm", "l", "archive.v6", "-mmt=4"});
    REQUIRE(list.ok());
    const ValidationResult validation = digamma::cli::validate(list.args);
    REQUIRE(!validation.ok());
    REQUIRE_EQ(validation.error, ParseError::kInvalidValue);
}

TEST(validate_overwrite_only_for_extract) {
    const ParseResult extract = parse_args({"dgm", "x", "archive.v6", "-y"});
    REQUIRE(extract.ok());
    REQUIRE(digamma::cli::validate(extract.args).ok());

    const ParseResult add = parse_args({"dgm", "a", "archive.v6", "file.txt", "-y"});
    REQUIRE(add.ok());
    const ValidationResult validation = digamma::cli::validate(add.args);
    REQUIRE(!validation.ok());
    REQUIRE_EQ(validation.error, ParseError::kInvalidValue);
}

TEST(validate_quiet_and_verbose_together) {
    const ParseResult result = parse_args({"dgm", "a", "archive.v6", "file.txt", "-q", "-v"});
    REQUIRE(result.ok());
    REQUIRE(digamma::cli::validate(result.args).ok());
}

TEST(validate_strict_checksums) {
    const auto check = [](std::initializer_list<const char*> args) {
        return digamma::cli::validate(parse_args(args).args);
    };

    REQUIRE(check({"dgm", "x", "archive.v6", "--strict-checksums"}).ok());
    REQUIRE(check({"dgm", "e", "archive.v6", "--strict-checksums"}).ok());
    REQUIRE(check({"dgm", "t", "archive.v6", "--strict-checksums"}).ok());

    REQUIRE_EQ(check({"dgm", "a", "archive.v6", "file.txt", "--strict-checksums"}).error,
               ParseError::kInvalidValue);
    REQUIRE_EQ(check({"dgm", "l", "archive.v6", "--strict-checksums"}).error,
               ParseError::kInvalidValue);
    REQUIRE_EQ(check({"dgm", "i", "archive.v6", "--strict-checksums"}).error,
               ParseError::kInvalidValue);
}

TEST(validate_codec) {
    const auto check = [](std::initializer_list<const char*> args) {
        return digamma::cli::validate(parse_args(args).args);
    };

    // add accepts every codec this build registers.
    REQUIRE(check({"dgm", "a", "archive.v6", "file.txt", "--codec=store"}).ok());
    REQUIRE(check({"dgm", "a", "archive.v6", "file.txt", "--codec=dglz"}).ok());
    REQUIRE(check({"dgm", "a", "archive.v6", "file.txt", "--codec=dglz2"}).ok());
    REQUIRE(check({"dgm", "a", "archive.v6", "file.txt", "--codec=media"}).ok());

    // An unknown name is a usage error, not a silent fallback to the default.
    const ValidationResult unknown =
        check({"dgm", "a", "archive.v6", "file.txt", "--codec=lzma"});
    REQUIRE(!unknown.ok());
    REQUIRE_EQ(unknown.error, ParseError::kInvalidValue);
    REQUIRE(contains(unknown.message, "unknown codec 'lzma'"));

    // Only add supports a codec.
    const ValidationResult list = check({"dgm", "l", "archive.v6", "--codec=dglz"});
    REQUIRE(!list.ok());
    REQUIRE_EQ(list.error, ParseError::kInvalidValue);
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

// --- overwrite prompt -------------------------------------------------------

TEST(parse_overwrite_answers) {
    REQUIRE_EQ(digamma::cli::parse_overwrite_answer("y"), OverwriteMode::kAll);
    REQUIRE_EQ(digamma::cli::parse_overwrite_answer(" YES "), OverwriteMode::kAll);
    REQUIRE_EQ(digamma::cli::parse_overwrite_answer("n"), OverwriteMode::kSkip);
    REQUIRE_EQ(digamma::cli::parse_overwrite_answer("s"), OverwriteMode::kSkip);
    REQUIRE_EQ(digamma::cli::parse_overwrite_answer("R"), OverwriteMode::kRename);
    REQUIRE(!digamma::cli::parse_overwrite_answer("maybe").has_value());
}

TEST(resolve_ask_overwrite_without_terminal) {
    OverwriteMode mode = OverwriteMode::kAsk;
    std::istringstream in;
    std::ostringstream err;
    const ValidationResult result = digamma::cli::resolve_ask_overwrite(mode, false, in, err);
    REQUIRE(!result.ok());
    REQUIRE_EQ(result.error, ParseError::kInvalidValue);
    REQUIRE(mode == OverwriteMode::kAsk);
}

TEST(resolve_ask_overwrite_prompts) {
    OverwriteMode mode = OverwriteMode::kAsk;
    std::istringstream in("r\n");
    std::ostringstream err;
    const ValidationResult result = digamma::cli::resolve_ask_overwrite(mode, true, in, err);
    REQUIRE(result.ok());
    REQUIRE_EQ(mode, OverwriteMode::kRename);
    REQUIRE(err.str().find("[y]es") != std::string::npos);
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

TEST(run_cli_info_default_resources) {
    const RunResult result = run({"dgm", "i"});
    REQUIRE_EQ(result.code, ExitCode::kOk);
    REQUIRE(contains(result.out, "resources: device auto"));
    REQUIRE(contains(result.out, "cpu-fallback yes"));
    REQUIRE(contains(result.out, "vram-limit none"));
}

TEST(run_cli_info_requested_resources) {
    const RunResult result = run({"dgm", "i", "--device=gpu:1", "--gpu-max-memory=2G"});
    REQUIRE_EQ(result.code, ExitCode::kOk);
    REQUIRE(contains(result.out, "device gpu:1"));
    REQUIRE(contains(result.out, "cpu-fallback no"));
    REQUIRE(contains(result.out, "vram-limit 2.0 GiB"));
}

TEST(run_cli_info_resources_json) {
    const RunResult result = run({"dgm", "i", "--json", "--device=cpu", "--gpu-max-memory=512M"});
    REQUIRE_EQ(result.code, ExitCode::kOk);
    REQUIRE(contains(result.out, "\"device\":\"cpu\""));
    REQUIRE(contains(result.out, "\"cpu_fallback\":true"));
    REQUIRE(contains(result.out, "\"vram_bytes\":536870912"));
}

TEST(run_cli_invalid_device) {
    const RunResult result = run({"dgm", "i", "--device=foo"});
    REQUIRE_EQ(result.code, ExitCode::kUsage);
    REQUIRE(contains(result.err, "invalid device"));
}

TEST(run_cli_add_list_test) {
    TempDir temp;
    digamma::test::write_text_file(temp.path() / "a.txt", "alpha");
    const std::string archive = temp.utf8() + "/archive.v6";
    const std::string file = temp.utf8() + "/a.txt";

    const RunResult added = run({"dgm", "a", archive.c_str(), file.c_str()});
    REQUIRE_EQ(added.code, ExitCode::kOk);

    const RunResult listed = run({"dgm", "l", archive.c_str()});
    REQUIRE_EQ(listed.code, ExitCode::kOk);
    REQUIRE(contains(listed.out, "a.txt"));

    const RunResult tested = run({"dgm", "t", archive.c_str()});
    REQUIRE_EQ(tested.code, ExitCode::kOk);
}

TEST(run_cli_extract) {
    TempDir temp;
    digamma::test::write_text_file(temp.path() / "a.txt", "alpha");
    const std::string archive = temp.utf8() + "/archive.v6";
    const std::string file = temp.utf8() + "/a.txt";
    const std::string out_dir = temp.utf8() + "/out";

    REQUIRE_EQ(run({"dgm", "a", archive.c_str(), file.c_str()}).code, ExitCode::kOk);

    const RunResult extracted =
        run({"dgm", "x", archive.c_str(), "-o", out_dir.c_str(), "-y"});
    REQUIRE_EQ(extracted.code, ExitCode::kOk);
    REQUIRE_EQ(read_file(temp.path() / "out" / "a.txt"), std::string("alpha"));
}

TEST(run_cli_block_alignment) {
    TempDir temp;
    digamma::test::write_text_file(temp.path() / "a.txt", "alpha");
    const std::string file = temp.utf8() + "/a.txt";

    const std::string archive512 = temp.utf8() + "/a512.v6";
    const std::string archive4096 = temp.utf8() + "/a4096.v6";
    REQUIRE_EQ(run({"dgm", "a", archive512.c_str(), file.c_str(), "--block-alignment=512"}).code,
               ExitCode::kOk);
    REQUIRE_EQ(run({"dgm", "a", archive4096.c_str(), file.c_str(), "--block-alignment=4096"}).code,
               ExitCode::kOk);

    // A smaller alignment means less padding for a small archive.
    REQUIRE(std::filesystem::file_size(temp.path() / "a512.v6") <
            std::filesystem::file_size(temp.path() / "a4096.v6"));

    const RunResult info = run({"dgm", "i", archive512.c_str()});
    REQUIRE_EQ(info.code, ExitCode::kOk);
    REQUIRE(contains(info.out, "block alignment: 512\n"));

    // A 512-aligned archive is an ordinary archive: test and extract read it.
    REQUIRE_EQ(run({"dgm", "t", archive512.c_str()}).code, ExitCode::kOk);
    const std::string out_dir = temp.utf8() + "/out";
    REQUIRE_EQ(run({"dgm", "x", archive512.c_str(), "-o", out_dir.c_str(), "-y"}).code,
               ExitCode::kOk);
    REQUIRE_EQ(read_file(temp.path() / "out" / "a.txt"), std::string("alpha"));
}

TEST(run_cli_block_alignment_default_stays_4096) {
    TempDir temp;
    digamma::test::write_text_file(temp.path() / "a.txt", "alpha");
    const std::string archive = temp.utf8() + "/archive.v6";
    const std::string file = temp.utf8() + "/a.txt";

    REQUIRE_EQ(run({"dgm", "a", archive.c_str(), file.c_str()}).code, ExitCode::kOk);
    const RunResult info = run({"dgm", "i", archive.c_str()});
    REQUIRE_EQ(info.code, ExitCode::kOk);
    REQUIRE(contains(info.out, "block alignment: 4096\n"));
}

TEST(run_cli_block_alignment_invalid) {
    TempDir temp;
    digamma::test::write_text_file(temp.path() / "a.txt", "alpha");
    const std::string archive = temp.utf8() + "/archive.v6";
    const std::string file = temp.utf8() + "/a.txt";

    const RunResult result =
        run({"dgm", "a", archive.c_str(), file.c_str(), "--block-alignment=1024"});
    REQUIRE_EQ(result.code, ExitCode::kUsage);
    REQUIRE(contains(result.err, "invalid block alignment"));
    REQUIRE(!std::filesystem::exists(temp.path() / "archive.v6"));
}

TEST(run_cli_block_size) {
    TempDir temp;
    digamma::test::write_text_file(temp.path() / "a.txt", "alpha");
    const std::string archive = temp.utf8() + "/archive.v6";
    const std::string file = temp.utf8() + "/a.txt";

    const RunResult added = run({"dgm", "a", archive.c_str(), file.c_str(), "--block-size=256K"});
    REQUIRE_EQ(added.code, ExitCode::kOk);

    const RunResult info = run({"dgm", "i", archive.c_str()});
    REQUIRE_EQ(info.code, ExitCode::kOk);
    REQUIRE(contains(info.out, "blocks: 1\n"));
    REQUIRE(contains(info.out, "default block size: 262144\n"));

    const RunResult info_json = run({"dgm", "i", "--json", archive.c_str()});
    REQUIRE_EQ(info_json.code, ExitCode::kOk);
    REQUIRE(contains(info_json.out, "\"blocks\":1"));
    REQUIRE(contains(info_json.out, "\"default_block_size\":262144"));

    REQUIRE_EQ(run({"dgm", "t", archive.c_str()}).code, ExitCode::kOk);
    const std::string out_dir = temp.utf8() + "/out";
    REQUIRE_EQ(run({"dgm", "x", archive.c_str(), "-o", out_dir.c_str(), "-y"}).code,
               ExitCode::kOk);
    REQUIRE_EQ(read_file(temp.path() / "out" / "a.txt"), std::string("alpha"));
}

TEST(run_cli_block_size_splits_large_input) {
    TempDir temp;
    const std::string data(300 * 1024, 'a');
    digamma::test::write_text_file(temp.path() / "big.txt", data);
    const std::string archive = temp.utf8() + "/archive.v6";
    const std::string file = temp.utf8() + "/big.txt";

    const RunResult added = run({"dgm", "a", archive.c_str(), file.c_str(), "--block-size=256K"});
    REQUIRE_EQ(added.code, ExitCode::kOk);

    // 300 KiB with 256 KiB blocks: one full block and one tail block.
    const RunResult info = run({"dgm", "i", archive.c_str()});
    REQUIRE_EQ(info.code, ExitCode::kOk);
    REQUIRE(contains(info.out, "blocks: 2\n"));
    REQUIRE(contains(info.out, "default block size: 262144\n"));

    const RunResult info_json = run({"dgm", "i", "--json", archive.c_str()});
    REQUIRE_EQ(info_json.code, ExitCode::kOk);
    REQUIRE(contains(info_json.out, "\"blocks\":2"));
    REQUIRE(contains(info_json.out, "\"default_block_size\":262144"));

    REQUIRE_EQ(run({"dgm", "t", archive.c_str()}).code, ExitCode::kOk);
    const std::string out_dir = temp.utf8() + "/out";
    REQUIRE_EQ(run({"dgm", "x", archive.c_str(), "-o", out_dir.c_str(), "-y"}).code,
               ExitCode::kOk);
    REQUIRE_EQ(read_file(temp.path() / "out" / "big.txt"), data);
}

TEST(run_cli_block_size_default_stays_4m) {
    TempDir temp;
    digamma::test::write_text_file(temp.path() / "a.txt", "alpha");
    const std::string archive = temp.utf8() + "/archive.v6";
    const std::string file = temp.utf8() + "/a.txt";

    REQUIRE_EQ(run({"dgm", "a", archive.c_str(), file.c_str()}).code, ExitCode::kOk);
    const RunResult info = run({"dgm", "i", archive.c_str()});
    REQUIRE_EQ(info.code, ExitCode::kOk);
    REQUIRE(contains(info.out, "default block size: 4194304\n"));
}

TEST(run_cli_block_size_invalid) {
    TempDir temp;
    digamma::test::write_text_file(temp.path() / "a.txt", "alpha");
    const std::string archive = temp.utf8() + "/archive.v6";
    const std::string file = temp.utf8() + "/a.txt";

    for (const char* option : {"--block-size=4097", "--block-size=128K", "--block-size=512M"}) {
        const RunResult result = run({"dgm", "a", archive.c_str(), file.c_str(), option});
        REQUIRE_EQ(result.code, ExitCode::kUsage);
        REQUIRE(contains(result.err, "invalid block size"));
        REQUIRE(!std::filesystem::exists(temp.path() / "archive.v6"));
    }
}

TEST(run_cli_ask_without_terminal_is_a_usage_error) {
    TempDir temp;
    digamma::test::write_text_file(temp.path() / "a.txt", "alpha");
    const std::string archive = temp.utf8() + "/archive.v6";
    const std::string file = temp.utf8() + "/a.txt";
    const std::string out_dir = temp.utf8() + "/out";

    REQUIRE_EQ(run({"dgm", "a", archive.c_str(), file.c_str()}).code, ExitCode::kOk);

    // Empty stdin: whether or not fd 0 is a terminal in the test process,
    // `ask` must end in a usage error instead of waiting.
    const RunResult extracted =
        run({"dgm", "x", archive.c_str(), "-o", out_dir.c_str()});
    REQUIRE_EQ(extracted.code, ExitCode::kUsage);
}

TEST(run_cli_missing_archive) {
    const RunResult result = run({"dgm", "l", "digamma_missing_archive_9f3a.v6"});
    REQUIRE_EQ(result.code, ExitCode::kFatal);
    REQUIRE(contains(result.err, "dgm: error:"));
}

TEST(run_cli_json_error) {
    const RunResult result = run({"dgm", "--json", "-z"});
    REQUIRE_EQ(result.code, ExitCode::kUsage);
    REQUIRE(contains(result.err, "\"schema\":\"dgm.error/1\""));
    REQUIRE(contains(result.err, "\"code\":\"unknown_option\""));
    REQUIRE(contains(result.err, "\"exit_code\":3"));
}

TEST(run_cli_json_list) {
    TempDir temp;
    digamma::test::write_text_file(temp.path() / "a.txt", "alpha");
    const std::string archive = temp.utf8() + "/archive.v6";
    const std::string file = temp.utf8() + "/a.txt";

    REQUIRE_EQ(run({"dgm", "a", archive.c_str(), file.c_str()}).code, ExitCode::kOk);

    const RunResult listed = run({"dgm", "l", "--json", archive.c_str()});
    REQUIRE_EQ(listed.code, ExitCode::kOk);
    REQUIRE(contains(listed.out, "\"schema\":\"dgm.list/1\""));
    REQUIRE(contains(listed.out, "\"path\":"));
    REQUIRE(contains(listed.out, "\"type\":\"file\""));
}

TEST(run_cli_test_json_report) {
    TempDir temp;
    digamma::test::write_text_file(temp.path() / "a.txt", "alpha");
    const std::string archive = temp.utf8() + "/archive.v6";
    const std::string file = temp.utf8() + "/a.txt";

    REQUIRE_EQ(run({"dgm", "a", archive.c_str(), file.c_str()}).code, ExitCode::kOk);

    const RunResult tested = run({"dgm", "t", "--json", archive.c_str()});
    REQUIRE_EQ(tested.code, ExitCode::kOk);
    REQUIRE(contains(tested.out, "\"schema\":\"dgm.test/1\""));
    REQUIRE(contains(tested.out, "\"status\":\"ok\""));
    REQUIRE(contains(tested.out, "\"blocks_checked\":"));
    REQUIRE(contains(tested.out, "\"blocks_unverified\":0"));
    REQUIRE(contains(tested.out, "\"checksums_complete\":true"));
}

TEST(run_cli_info_shows_codecs) {
    TempDir temp;
    digamma::test::write_text_file(temp.path() / "data.txt", std::string(64 * 1024, 'a'));
    const std::string archive = temp.utf8() + "/archive.v6";
    const std::string file = temp.utf8() + "/data.txt";

    REQUIRE_EQ(run({"dgm", "a", archive.c_str(), file.c_str()}).code, ExitCode::kOk);

    const RunResult info = run({"dgm", "i", archive.c_str()});
    REQUIRE_EQ(info.code, ExitCode::kOk);
    REQUIRE(contains(info.out, "codec dglz2 (id 0x11, params 24 B)"));
}

TEST(run_cli_add_codec_selection) {
    TempDir temp;
    const std::string data(64 * 1024, 'a');
    digamma::test::write_text_file(temp.path() / "data.txt", data);
    const std::string file = temp.utf8() + "/data.txt";

    // STORE: blocks are written uncompressed and the codec table stays empty.
    const std::string store_archive = temp.utf8() + "/store.v6";
    REQUIRE_EQ(run({"dgm", "a", "--codec=store", store_archive.c_str(), file.c_str()}).code,
               ExitCode::kOk);
    const RunResult store_info = run({"dgm", "i", store_archive.c_str()});
    REQUIRE_EQ(store_info.code, ExitCode::kOk);
    REQUIRE(contains(store_info.out, "codecs: none"));

    // DGLZ2: the TOC carries its parameter block, so test and extract decode.
    const std::string dglz2_archive = temp.utf8() + "/dglz2.v6";
    REQUIRE_EQ(run({"dgm", "a", "--codec=dglz2", dglz2_archive.c_str(), file.c_str()}).code,
               ExitCode::kOk);
    const RunResult dglz2_info = run({"dgm", "i", dglz2_archive.c_str()});
    REQUIRE_EQ(dglz2_info.code, ExitCode::kOk);
    REQUIRE(contains(dglz2_info.out, "codec dglz2 (id 0x11, params 24 B)"));

    REQUIRE_EQ(run({"dgm", "t", dglz2_archive.c_str()}).code, ExitCode::kOk);
    const std::string out_dir = temp.utf8() + "/out";
    REQUIRE_EQ(run({"dgm", "x", dglz2_archive.c_str(), "-o", out_dir.c_str(), "-y"}).code,
               ExitCode::kOk);
    REQUIRE_EQ(read_file(temp.path() / "out" / "data.txt"), data);

    // MEDIA is selected only explicitly and requires reader revision 7 when a
    // compressed MEDIA schema1/recipe0 block is actually present (schema2
    // raises the requirement to revision 8).
    const std::string media_archive = temp.utf8() + "/media.v6";
    REQUIRE_EQ(run({"dgm", "a", "--codec=media", media_archive.c_str(), file.c_str()}).code,
               ExitCode::kOk);
    const RunResult media_info = run({"dgm", "i", media_archive.c_str()});
    REQUIRE_EQ(media_info.code, ExitCode::kOk);
    REQUIRE(contains(media_info.out, "codec media (id 0x12, params 24 B)"));
    REQUIRE(contains(media_info.out, "min reader 7"));
    REQUIRE_EQ(run({"dgm", "t", media_archive.c_str()}).code, ExitCode::kOk);
    const std::string media_out = temp.utf8() + "/media-out";
    REQUIRE_EQ(run({"dgm", "x", media_archive.c_str(), "-o", media_out.c_str(), "-y"}).code,
               ExitCode::kOk);
    REQUIRE_EQ(read_file(temp.path() / "media-out" / "data.txt"), data);

    // A selected MEDIA codec with STORE-only compression does not require
    // revision 7 and does not add a MEDIA codec-table entry.
    const std::string media_store_archive = temp.utf8() + "/media-store.v6";
    REQUIRE_EQ(run({"dgm", "a", "--codec=media", "-mx=0", media_store_archive.c_str(),
                    file.c_str()})
                   .code,
               ExitCode::kOk);
    const RunResult media_store_info = run({"dgm", "i", media_store_archive.c_str()});
    REQUIRE_EQ(media_store_info.code, ExitCode::kOk);
    REQUIRE(contains(media_store_info.out, "min reader 6"));
    REQUIRE(contains(media_store_info.out, "codecs: none"));

    // Explicit DGLZ v1 stays available.
    const std::string dglz_archive = temp.utf8() + "/dglz.v6";
    REQUIRE_EQ(run({"dgm", "a", "--codec=dglz", dglz_archive.c_str(), file.c_str()}).code,
               ExitCode::kOk);
    const RunResult dglz_info = run({"dgm", "i", dglz_archive.c_str()});
    REQUIRE_EQ(dglz_info.code, ExitCode::kOk);
    REQUIRE(contains(dglz_info.out, "codec dglz (id 0x10, params 24 B)"));

    // No --codec keeps the DGLZ2 default.
    const std::string default_archive = temp.utf8() + "/default.v6";
    REQUIRE_EQ(run({"dgm", "a", default_archive.c_str(), file.c_str()}).code, ExitCode::kOk);
    const RunResult default_info = run({"dgm", "i", default_archive.c_str()});
    REQUIRE(contains(default_info.out, "codec dglz2 (id 0x11"));
}

TEST(run_cli_unknown_codec) {
    TempDir temp;
    digamma::test::write_text_file(temp.path() / "a.txt", "alpha");
    const std::string archive = temp.utf8() + "/archive.v6";
    const std::string file = temp.utf8() + "/a.txt";

    const RunResult result = run({"dgm", "a", archive.c_str(), file.c_str(), "--codec=lzma"});
    REQUIRE_EQ(result.code, ExitCode::kUsage);
    REQUIRE(contains(result.err, "unknown codec 'lzma'"));
}

TEST(run_cli_progress_json) {
    TempDir temp;
    digamma::test::write_text_file(temp.path() / "a.txt", "alpha");
    const std::string archive = temp.utf8() + "/archive.v6";
    const std::string file = temp.utf8() + "/a.txt";

    REQUIRE_EQ(run({"dgm", "a", archive.c_str(), file.c_str()}).code, ExitCode::kOk);

    const RunResult tested = run({"dgm", "t", archive.c_str(), "--progress=json"});
    REQUIRE_EQ(tested.code, ExitCode::kOk);
    REQUIRE(contains(tested.err, "\"schema\":\"dgm.progress/1\""));
    REQUIRE(contains(tested.err, "\"event\":\"start\""));
    REQUIRE(contains(tested.err, "\"event\":\"progress\""));
    REQUIRE(contains(tested.err, "\"phase\":\"verify\""));
    REQUIRE(contains(tested.err, "\"event\":\"finish\""));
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

TEST(run_cli_update_not_implemented) {
    const RunResult result = run({"dgm", "u", "archive.v6"});
    REQUIRE_EQ(result.code, ExitCode::kFatal);
    REQUIRE(contains(result.err, "not implemented yet"));
}

TEST(run_cli_help_marks_only_unimplemented_commands) {
    const RunResult result = run({"dgm", "h"});
    REQUIRE_EQ(result.code, ExitCode::kOk);
    REQUIRE(contains(result.out, "update files in the archive (not implemented yet)"));
    REQUIRE(contains(result.out, "delete files from the archive (not implemented yet)"));
    REQUIRE(!contains(result.out, "add files to the archive (not implemented yet)"));
    REQUIRE(!contains(result.out, "extract files with full paths (not implemented yet)"));
    REQUIRE(!contains(result.out, "extract files without paths (not implemented yet)"));
    REQUIRE(!contains(result.out, "list archive contents (not implemented yet)"));
    REQUIRE(!contains(result.out, "test archive integrity (not implemented yet)"));
    REQUIRE(!contains(result.out, "show archive information (not implemented yet)"));
}

TEST(run_cli_no_command_help) {
    // Human output keeps the help text after the error.
    const RunResult text = run({"dgm"});
    REQUIRE_EQ(text.code, ExitCode::kUsage);
    REQUIRE(contains(text.err, "no command given"));
    REQUIRE(contains(text.err, "Usage:"));

    // JSON output carries only the dgm.error/1 document.
    const RunResult json = run({"dgm", "--json"});
    REQUIRE_EQ(json.code, ExitCode::kUsage);
    REQUIRE(contains(json.err, "\"schema\":\"dgm.error/1\""));
    REQUIRE(contains(json.err, "\"code\":\"no_command\""));
    REQUIRE(!contains(json.err, "Usage:"));
    REQUIRE(!contains(json.err, "Commands:"));
}
