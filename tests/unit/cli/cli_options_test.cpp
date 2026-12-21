#include <cstddef>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "../fs/temp_dir.hpp"
#include "args.hpp"
#include "test.hpp"

using digamma::cli::CommandKind;
using digamma::cli::OverwriteMode;
using digamma::cli::ParseError;
using digamma::cli::ParseResult;
using digamma::cli::ProgressMode;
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

std::string join(const std::vector<std::string>& values, std::string_view separator) {
    std::string text;
    for (std::size_t index = 0; index < values.size(); ++index) {
        if (index > 0) {
            text.append(separator);
        }
        text += values[index];
    }
    return text;
}

}  // namespace

// --- basic switches ---------------------------------------------------------

TEST(stdin_and_stdout_switches) {
    const ParseResult result = parse_args({"dgm", "a", "-si", "-so", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE(result.args.options.stdin_data);
    REQUIRE(result.args.options.stdout_output);
}

TEST(multithread_auto) {
    const ParseResult result = parse_args({"dgm", "a", "-mmt", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE(result.args.options.multithread);
    REQUIRE(!result.args.options.threads.has_value());
}

TEST(multithread_count) {
    const ParseResult short_form = parse_args({"dgm", "a", "-mmt=4", "archive.v6"});
    REQUIRE(short_form.ok());
    REQUIRE_EQ(short_form.args.options.threads.value(), 4);

    const ParseResult long_form = parse_args({"dgm", "a", "--threads=8", "archive.v6"});
    REQUIRE(long_form.ok());
    REQUIRE_EQ(long_form.args.options.threads.value(), 8);
}

TEST(threads_invalid) {
    const ParseResult result = parse_args({"dgm", "a", "--threads=zero", "archive.v6"});
    REQUIRE(!result.ok());
    REQUIRE_EQ(result.error, ParseError::kInvalidValue);
}

TEST(yes_sets_overwrite_all) {
    const ParseResult result = parse_args({"dgm", "x", "-y", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.options.overwrite, OverwriteMode::kAll);
}

TEST(overwrite_modes) {
    struct Case {
        const char* value;
        OverwriteMode mode;
    };
    constexpr Case cases[] = {
        {"all", OverwriteMode::kAll},         {"skip", OverwriteMode::kSkip},
        {"rename", OverwriteMode::kRename},   {"rename-new", OverwriteMode::kRenameNew},
        {"none", OverwriteMode::kNone},       {"ask", OverwriteMode::kAsk},
    };
    for (const Case& item : cases) {
        const std::string token = std::string("--overwrite=") + item.value;
        const ParseResult result = parse_args({"dgm", "x", token.c_str(), "archive.v6"});
        REQUIRE(result.ok());
        REQUIRE_EQ(result.args.options.overwrite, item.mode);
    }
}

TEST(overwrite_invalid_mode) {
    const ParseResult result = parse_args({"dgm", "x", "--overwrite=maybe", "archive.v6"});
    REQUIRE(!result.ok());
    REQUIRE_EQ(result.error, ParseError::kInvalidValue);
}

// --- filters ----------------------------------------------------------------

TEST(exclude_value_forms_are_equivalent) {
    const ParseResult separated = parse_args({"dgm", "a", "-x", "*.tmp", "archive.v6"});
    REQUIRE(separated.ok());
    REQUIRE_EQ(separated.args.options.excludes.front(), std::string("*.tmp"));

    const ParseResult bang = parse_args({"dgm", "a", "-x!*.tmp", "archive.v6"});
    REQUIRE(bang.ok());
    REQUIRE_EQ(bang.args.options.excludes.front(), std::string("*.tmp"));

    const ParseResult equals = parse_args({"dgm", "a", "-x=*.tmp", "archive.v6"});
    REQUIRE(equals.ok());
    REQUIRE_EQ(equals.args.options.excludes.front(), std::string("*.tmp"));

    const ParseResult long_separated = parse_args({"dgm", "a", "--exclude", "*.tmp", "archive.v6"});
    REQUIRE(long_separated.ok());
    REQUIRE_EQ(long_separated.args.options.excludes.front(), std::string("*.tmp"));

    const ParseResult long_equals = parse_args({"dgm", "a", "--exclude=*.tmp", "archive.v6"});
    REQUIRE(long_equals.ok());
    REQUIRE_EQ(long_equals.args.options.excludes.front(), std::string("*.tmp"));
}

TEST(exclude_repeated) {
    const ParseResult result =
        parse_args({"dgm", "a", "-x", "*.tmp", "--exclude", "*.log", "-x!cache", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.options.excludes.size(), std::size_t{3});
    REQUIRE_EQ(join(result.args.options.excludes, ","), std::string("*.tmp,*.log,cache"));
}

TEST(include_repeated) {
    const ParseResult result =
        parse_args({"dgm", "a", "-i", "*.cpp", "-i!*.h", "--include", "*.md", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.options.includes.size(), std::size_t{3});
    REQUIRE_EQ(join(result.args.options.includes, ","), std::string("*.cpp,*.h,*.md"));
}

TEST(empty_patterns_are_rejected) {
    const char* const bad[] = {"-x!", "--exclude=", "-i!", "--include="};
    for (const char* token : bad) {
        const ParseResult result = parse_args({"dgm", "a", token, "archive.v6"});
        REQUIRE(!result.ok());
        REQUIRE_EQ(result.error, ParseError::kInvalidValue);
    }
}

// --- counters, output modes -------------------------------------------------

TEST(verbose_and_quiet_counters) {
    const ParseResult verbose = parse_args({"dgm", "a", "-v", "-v", "archive.v6"});
    REQUIRE(verbose.ok());
    REQUIRE_EQ(verbose.args.options.verbose, 2);

    const ParseResult quiet = parse_args({"dgm", "a", "-q", "--quiet", "archive.v6"});
    REQUIRE(quiet.ok());
    REQUIRE_EQ(quiet.args.options.quiet, 2);

    const ParseResult both = parse_args({"dgm", "a", "-q", "-v", "archive.v6"});
    REQUIRE(both.ok());
    REQUIRE_EQ(both.args.options.quiet, 1);
    REQUIRE_EQ(both.args.options.verbose, 1);
}

TEST(json_flag) {
    const ParseResult result = parse_args({"dgm", "a", "--json", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE(result.args.options.json);
}

TEST(progress_modes) {
    struct Case {
        const char* token;
        ProgressMode mode;
    };
    constexpr Case cases[] = {
        {"--progress=auto", ProgressMode::kAuto},   {"--progress=bar", ProgressMode::kBar},
        {"--progress=plain", ProgressMode::kPlain}, {"--progress=none", ProgressMode::kNone},
        {"--progress=json", ProgressMode::kJson},
    };
    for (const Case& item : cases) {
        const ParseResult result = parse_args({"dgm", "a", item.token, "archive.v6"});
        REQUIRE(result.ok());
        REQUIRE_EQ(result.args.options.progress, item.mode);
    }

    const ParseResult disabled = parse_args({"dgm", "a", "-bd", "archive.v6"});
    REQUIRE(disabled.ok());
    REQUIRE_EQ(disabled.args.options.progress, ProgressMode::kNone);
}

TEST(progress_invalid_mode) {
    const ParseResult result = parse_args({"dgm", "a", "--progress=loud", "archive.v6"});
    REQUIRE(!result.ok());
    REQUIRE_EQ(result.error, ParseError::kInvalidValue);
}

TEST(dry_run_and_codec) {
    const ParseResult result = parse_args({"dgm", "a", "--dry-run", "--codec=lzma", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE(result.args.options.dry_run);
    REQUIRE(result.args.options.codec.has_value());
    REQUIRE_EQ(result.args.options.codec.value(), std::string("lzma"));
}

// --- password ---------------------------------------------------------------

TEST(password_forms) {
    const ParseResult attached = parse_args({"dgm", "x", "-psecret", "archive.v6"});
    REQUIRE(attached.ok());
    REQUIRE_EQ(attached.args.options.password.value(), std::string("secret"));

    const ParseResult equals = parse_args({"dgm", "x", "-p=secret", "archive.v6"});
    REQUIRE(equals.ok());
    REQUIRE_EQ(equals.args.options.password.value(), std::string("secret"));

    const ParseResult prompt = parse_args({"dgm", "x", "-p", "archive.v6"});
    REQUIRE(prompt.ok());
    REQUIRE(prompt.args.options.password.has_value());
    REQUIRE(prompt.args.options.password->empty());

    const ParseResult long_form = parse_args({"dgm", "x", "--password=hunter2", "archive.v6"});
    REQUIRE(long_form.ok());
    REQUIRE_EQ(long_form.args.options.password.value(), std::string("hunter2"));
}

// --- value forms ------------------------------------------------------------

TEST(output_directory_forms) {
    for (const char* token : {"-oout", "-o=out"}) {
        const ParseResult result = parse_args({"dgm", "x", token, "archive.v6"});
        REQUIRE(result.ok());
        REQUIRE_EQ(result.args.options.output_dir.value(), std::string("out"));
    }

    const ParseResult separated = parse_args({"dgm", "x", "-o", "out", "archive.v6"});
    REQUIRE(separated.ok());
    REQUIRE_EQ(separated.args.options.output_dir.value(), std::string("out"));
}

TEST(compression_level_forms) {
    for (const char* token : {"-mx=9", "-mx9"}) {
        const ParseResult result = parse_args({"dgm", "a", token, "archive.v6"});
        REQUIRE(result.ok());
        REQUIRE_EQ(result.args.options.level.value(), 9);
    }

    const ParseResult missing = parse_args({"dgm", "a", "-mx", "archive.v6"});
    REQUIRE(!missing.ok());
    REQUIRE_EQ(missing.error, ParseError::kMissingValue);
}

TEST(single_dash_long_names_are_not_short_prefixes) {
    // -overwrite is the long option, never "-o verwrite".
    const ParseResult overwrite = parse_args({"dgm", "x", "-overwrite=skip", "archive.v6"});
    REQUIRE(overwrite.ok());
    REQUIRE_EQ(overwrite.args.options.overwrite, OverwriteMode::kSkip);
    REQUIRE(!overwrite.args.options.output_dir.has_value());

    const ParseResult missing_value = parse_args({"dgm", "x", "-overwrite", "archive.v6"});
    REQUIRE(!missing_value.ok());
    REQUIRE_EQ(missing_value.error, ParseError::kMissingValue);
    REQUIRE(!missing_value.args.options.output_dir.has_value());

    // -password is the long option, never "-p assword".
    const ParseResult password = parse_args({"dgm", "x", "-password=secret", "archive.v6"});
    REQUIRE(password.ok());
    REQUIRE_EQ(password.args.options.password.value(), std::string("secret"));
}

TEST(info_needs_no_archive) {
    const ParseResult result = parse_args({"dgm", "i"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.command, CommandKind::kInfo);
    REQUIRE(result.args.operands.empty());
}

TEST(unknown_option_still_fails) {
    const ParseResult result = parse_args({"dgm", "a", "-z", "archive.v6"});
    REQUIRE(!result.ok());
    REQUIRE_EQ(result.error, ParseError::kUnknownOption);
}

// --- command position, `--`, list files -------------------------------------

TEST(h_is_help_only_in_command_position) {
    const ParseResult help = parse_args({"dgm", "h"});
    REQUIRE(help.ok());
    REQUIRE(help.args.show_help);

    const ParseResult operand = parse_args({"dgm", "a", "archive.v6", "h"});
    REQUIRE(operand.ok());
    REQUIRE(!operand.args.show_help);
    REQUIRE_EQ(operand.args.operands.size(), std::size_t{2});
    REQUIRE_EQ(operand.args.operands[1], std::string("h"));

    const ParseResult after_command = parse_args({"dgm", "a", "archive.v6", "help"});
    REQUIRE(after_command.ok());
    REQUIRE(!after_command.args.show_help);
    REQUIRE_EQ(after_command.args.operands[0], std::string("archive.v6"));
    REQUIRE_EQ(after_command.args.operands[1], std::string("help"));
}

TEST(double_dash_ends_options) {
    const ParseResult result = parse_args({"dgm", "a", "--", "archive.v6", "-mx=9"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.operands.size(), std::size_t{2});
    REQUIRE_EQ(result.args.operands[0], std::string("archive.v6"));
    REQUIRE_EQ(result.args.operands[1], std::string("-mx=9"));
    REQUIRE(!result.args.options.level.has_value());
}

TEST(double_dash_still_selects_the_command) {
    const ParseResult result = parse_args({"dgm", "--", "a", "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.command, CommandKind::kAdd);
    REQUIRE_EQ(result.args.operands.size(), std::size_t{1});

    const ParseResult help = parse_args({"dgm", "--", "h"});
    REQUIRE(help.ok());
    REQUIRE(help.args.show_help);
}

TEST(list_file_operands_and_forced_operands) {
    TempDir temp;
    digamma::test::write_text_file(temp.path() / "list.txt", "archive.v6\n-mx=9\nh\n");

    const std::string token = "@" + temp.utf8() + "/list.txt";
    const ParseResult result = parse_args({"dgm", "a", token.c_str()});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.operands.size(), std::size_t{3});
    REQUIRE_EQ(result.args.operands[0], std::string("archive.v6"));
    // Lines of a list file are always operands, never options or commands.
    REQUIRE_EQ(result.args.operands[1], std::string("-mx=9"));
    REQUIRE_EQ(result.args.operands[2], std::string("h"));
    REQUIRE(!result.args.options.level.has_value());
    REQUIRE(!result.args.show_help);
}

TEST(list_file_is_not_expanded_in_option_values) {
    TempDir temp;
    digamma::test::write_text_file(temp.path() / "patterns.txt", "*.tmp\n*.log\n");

    const std::string token = "@" + temp.utf8() + "/patterns.txt";
    const ParseResult result = parse_args({"dgm", "a", "-x", token.c_str(), "archive.v6"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.options.excludes.size(), std::size_t{1});
    REQUIRE_EQ(result.args.options.excludes.front(), token);
}

TEST(list_file_after_double_dash_is_literal) {
    const ParseResult result = parse_args({"dgm", "a", "archive.v6", "--", "@not-a-list"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.operands.size(), std::size_t{2});
    REQUIRE_EQ(result.args.operands[1], std::string("@not-a-list"));
}

TEST(at_escape_yields_a_literal_operand) {
    const ParseResult result = parse_args({"dgm", "a", "archive.v6", "@@name"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.operands.size(), std::size_t{2});
    REQUIRE_EQ(result.args.operands[1], std::string("@name"));
}

TEST(list_file_missing) {
    const ParseResult result = parse_args({"dgm", "a", "@digamma_missing_list_9f3a.txt"});
    REQUIRE(!result.ok());
    REQUIRE_EQ(result.error, ParseError::kListFile);
}

// --- UTF-8 and auto extension ------------------------------------------------

TEST(utf8_arguments_round_trip) {
    const ParseResult result =
        parse_args({"dgm", "a", "архив.v6", "файл.txt", "-x", "временные/*.tmp"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.operands.size(), std::size_t{2});
    REQUIRE_EQ(result.args.operands[0], std::string("архив.v6"));
    REQUIRE_EQ(result.args.operands[1], std::string("файл.txt"));
    REQUIRE_EQ(result.args.options.excludes.front(), std::string("временные/*.tmp"));
}

TEST(auto_extension) {
    REQUIRE_EQ(digamma::cli::apply_auto_extension("digamma_missing_archive_9f3a"),
               std::string("digamma_missing_archive_9f3a.v6"));
    REQUIRE_EQ(digamma::cli::apply_auto_extension("archive.v6"), std::string("archive.v6"));

    TempDir temp;
    digamma::test::write_text_file(temp.path() / "noext", "data");
    const std::string existing = temp.utf8() + "/noext";
    REQUIRE_EQ(digamma::cli::apply_auto_extension(existing), existing);
}

TEST(parse_applies_auto_extension) {
    const ParseResult result = parse_args({"dgm", "a", "digamma_missing_archive_9f3a"});
    REQUIRE(result.ok());
    REQUIRE_EQ(result.args.operands.front(), std::string("digamma_missing_archive_9f3a.v6"));

    const ParseResult disabled =
        parse_args({"dgm", "a", "--no-auto-ext", "digamma_missing_archive_9f3a"});
    REQUIRE(disabled.ok());
    REQUIRE_EQ(disabled.args.operands.front(), std::string("digamma_missing_archive_9f3a"));
}

TEST(strict_checksums_flag) {
    const ParseResult long_form = parse_args({"dgm", "t", "archive.v6", "--strict-checksums"});
    REQUIRE(long_form.ok());
    REQUIRE(long_form.args.options.strict_checksums);

    const ParseResult single_dash = parse_args({"dgm", "x", "archive.v6", "-strict-checksums"});
    REQUIRE(single_dash.ok());
    REQUIRE(single_dash.args.options.strict_checksums);

    const ParseResult absent = parse_args({"dgm", "t", "archive.v6"});
    REQUIRE(absent.ok());
    REQUIRE(!absent.args.options.strict_checksums);
}

// --- device and resource selection ------------------------------------------

TEST(device_forms) {
    const auto parse_device = [](const char* token) {
        return parse_args({"dgm", "i", token});
    };

    const ParseResult automatic = parse_device("--device=auto");
    REQUIRE(automatic.ok());
    REQUIRE(!automatic.args.options.resources.device.has_value());

    const ParseResult cpu = parse_device("--device=cpu");
    REQUIRE(cpu.ok());
    REQUIRE(cpu.args.options.resources.device.has_value());
    REQUIRE_EQ(cpu.args.options.resources.device.value(), -1);

    const ParseResult gpu = parse_device("--device=gpu");
    REQUIRE(gpu.ok());
    REQUIRE(!gpu.args.options.resources.device.has_value());
    REQUIRE(!gpu.args.options.resources.allow_cpu_fallback);

    const ParseResult gpu_index = parse_device("--device=gpu:2");
    REQUIRE(gpu_index.ok());
    REQUIRE_EQ(gpu_index.args.options.resources.device.value(), 2);
    REQUIRE(!gpu_index.args.options.resources.allow_cpu_fallback);

    const ParseResult bare_index = parse_device("--device=3");
    REQUIRE(bare_index.ok());
    REQUIRE_EQ(bare_index.args.options.resources.device.value(), 3);
    REQUIRE(!bare_index.args.options.resources.allow_cpu_fallback);
}

TEST(device_invalid_forms) {
    const char* const bad[] = {
        "--device=foo", "--device=gpu:-1", "--device=-1", "--device=gpu:",
        "--device=gpu:x", "--device=",
    };
    for (const char* token : bad) {
        const ParseResult result = parse_args({"dgm", "i", token});
        REQUIRE(!result.ok());
        REQUIRE_EQ(result.error, ParseError::kInvalidValue);
    }
}

TEST(cpu_fallback_last_one_wins) {
    const auto parse_fallback = [](std::initializer_list<const char*> extra) {
        std::vector<std::string> argv{"dgm", "i"};
        for (const char* token : extra) {
            argv.emplace_back(token);
        }
        return digamma::cli::parse(argv);
    };

    REQUIRE(!parse_fallback({"--no-cpu-fallback"}).args.options.resources.allow_cpu_fallback);
    REQUIRE(parse_fallback({"--cpu-fallback"}).args.options.resources.allow_cpu_fallback);
    REQUIRE(parse_fallback({"--no-cpu-fallback", "--cpu-fallback"}).args.options.resources.allow_cpu_fallback);
    REQUIRE(!parse_fallback({"--cpu-fallback", "--no-cpu-fallback"}).args.options.resources.allow_cpu_fallback);
    // A GPU device form clears the fallback when it is seen; later flags win.
    REQUIRE(parse_fallback({"--device=gpu", "--cpu-fallback"}).args.options.resources.allow_cpu_fallback);
    REQUIRE(!parse_fallback({"--cpu-fallback", "--device=gpu"}).args.options.resources.allow_cpu_fallback);
}

TEST(gpu_max_memory_forms) {
    const auto parse_limit = [](const char* token) {
        return parse_args({"dgm", "i", token});
    };

    const ParseResult no_suffix = parse_limit("--gpu-max-memory=512");
    REQUIRE(no_suffix.ok());
    REQUIRE_EQ(no_suffix.args.options.resources.vram_bytes.value(), 512ull * 1024ull * 1024ull);

    const ParseResult kilobytes = parse_limit("--gpu-max-memory=64K");
    REQUIRE(kilobytes.ok());
    REQUIRE_EQ(kilobytes.args.options.resources.vram_bytes.value(), 64ull * 1024ull);

    const ParseResult megabytes = parse_limit("--gpu-max-memory=3M");
    REQUIRE(megabytes.ok());
    REQUIRE_EQ(megabytes.args.options.resources.vram_bytes.value(), 3ull * 1024ull * 1024ull);

    const ParseResult gigabytes = parse_limit("--gpu-max-memory=2G");
    REQUIRE(gigabytes.ok());
    REQUIRE_EQ(gigabytes.args.options.resources.vram_bytes.value(), 2ull * 1024ull * 1024ull * 1024ull);

    const ParseResult lowercase = parse_limit("--gpu-max-memory=1g");
    REQUIRE(lowercase.ok());
    REQUIRE_EQ(lowercase.args.options.resources.vram_bytes.value(), 1024ull * 1024ull * 1024ull);

    const ParseResult repeated =
        parse_args({"dgm", "i", "--gpu-max-memory=1G", "--gpu-max-memory=512M"});
    REQUIRE(repeated.ok());
    REQUIRE_EQ(repeated.args.options.resources.vram_bytes.value(), 512ull * 1024ull * 1024ull);
}

TEST(gpu_max_memory_invalid) {
    const char* const bad[] = {
        "--gpu-max-memory=0", "--gpu-max-memory=abc", "--gpu-max-memory=10%",
        "--gpu-max-memory=1T", "--gpu-max-memory=-5", "--gpu-max-memory=",
        "--gpu-max-memory=1.5G",
    };
    for (const char* token : bad) {
        const ParseResult result = parse_args({"dgm", "i", token});
        REQUIRE(!result.ok());
        REQUIRE_EQ(result.error, ParseError::kInvalidValue);
    }
}
