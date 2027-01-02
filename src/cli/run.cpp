#include "run.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <iostream>
#include <istream>
#include <optional>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "digamma/codec/stream.hpp"
#include "digamma/core/archive.hpp"
#include "digamma/fs/path.hpp"
#include "digamma/fs/walk.hpp"
#include "digamma/version.hpp"
#include "output.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

// Defined by src/cli/CMakeLists.txt from the DIGAMMA_WITH_CUDA option.
#ifndef DIGAMMA_CUDA_ENABLED
#define DIGAMMA_CUDA_ENABLED 0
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
    bool supports_strict_checksums;
    bool supports_resources;
};

// What each command accepts in v1. Anything false is rejected by validate()
// with an explicit "not supported yet" error instead of being ignored.
constexpr CommandCapabilities kCapabilities[] = {
    // kind                     name            arch  filt  pass  codec thr   in    out   ow    dry   strict res
    {CommandKind::kAdd, "add", true, false, false, true, true, false, false, false, false, false, true},
    {CommandKind::kExtract, "extract", true, true, false, false, true, false, false, true, false, true, true},
    {CommandKind::kExtractFlat, "extract-flat", true, true, false, false, true, false, false, true, false, true, true},
    {CommandKind::kList, "list", true, true, false, false, false, false, false, false, false, false, false},
    {CommandKind::kTest, "test", true, false, false, false, false, false, false, false, false, true, true},
    {CommandKind::kUpdate, "update", true, false, false, false, false, false, false, false, false, false, false},
    {CommandKind::kDelete, "delete", true, false, false, false, false, false, false, false, false, false, false},
    {CommandKind::kInfo, "info", false, false, false, false, false, false, false, false, false, false, true},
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

// The CLI is UTF-8 everywhere; std::filesystem wants the native encoding.
std::filesystem::path native_path(std::string_view utf8) {
#ifdef _WIN32
    return std::filesystem::path(digamma::fs::utf8_to_wide(utf8));
#else
    return std::filesystem::path(std::string(utf8));
#endif
}

core::Compression compression_from_level(std::optional<int> level) {
    if (!level.has_value()) {
        return core::Compression::kAuto;
    }
    if (*level == 0) {
        return core::Compression::kStore;
    }
    if (*level <= 5) {
        return core::Compression::kFast;
    }
    return core::Compression::kMax;
}

int thread_count(const Options& options) {
    if (options.threads.has_value()) {
        return *options.threads;
    }
    if (options.multithread) {
        const unsigned hardware = std::thread::hardware_concurrency();
        return hardware == 0 ? 1 : static_cast<int>(hardware);
    }
    return 1;
}

core::OverwriteMode core_overwrite(OverwriteMode mode) {
    switch (mode) {
        case OverwriteMode::kAsk:  // resolved before this point
        case OverwriteMode::kNone:
            return core::OverwriteMode::kNone;
        case OverwriteMode::kSkip:
            return core::OverwriteMode::kSkip;
        case OverwriteMode::kAll:
            return core::OverwriteMode::kAll;
        case OverwriteMode::kRename:
            return core::OverwriteMode::kRename;
        case OverwriteMode::kRenameNew:
            return core::OverwriteMode::kRenameNew;
    }
    return core::OverwriteMode::kNone;
}

// --- cancellation -----------------------------------------------------------

static_assert(std::atomic_bool::is_always_lock_free,
              "the cancel flag is touched from a signal handler");

std::atomic_bool g_cancel_requested{false};

// One process-wide cancel flag shared by every run_cli call: run_cli is not
// reentrant (no concurrent or nested invocations in one process), because a
// second CancelGuard would clear the flag and reinstall the handler of the
// first. The CLI entry point is called once per process, which is fine.

#ifdef _WIN32
BOOL WINAPI handle_console_ctrl(DWORD type) {
    if (type != CTRL_C_EVENT && type != CTRL_BREAK_EVENT) {
        return FALSE;
    }
    if (g_cancel_requested.exchange(true)) {
        return FALSE;  // second Ctrl+C: fall through to the default handler
    }
    return TRUE;
}
#else
void handle_sigint(int) {
    if (g_cancel_requested.exchange(true)) {
        std::signal(SIGINT, SIG_DFL);
        std::raise(SIGINT);  // second Ctrl+C terminates right away
    }
}
#endif

// Installs a Ctrl+C handler for one run_cli call and clears the flag after.
class CancelGuard {
public:
    CancelGuard() {
        g_cancel_requested.store(false);
#ifdef _WIN32
        installed_ = ::SetConsoleCtrlHandler(handle_console_ctrl, TRUE) != 0;
#else
        previous_ = std::signal(SIGINT, handle_sigint);
#endif
    }

    ~CancelGuard() {
#ifdef _WIN32
        if (installed_) {
            ::SetConsoleCtrlHandler(handle_console_ctrl, FALSE);
        }
#else
        std::signal(SIGINT, previous_);
#endif
    }

    CancelGuard(const CancelGuard&) = delete;
    CancelGuard& operator=(const CancelGuard&) = delete;
    CancelGuard(CancelGuard&&) = delete;
    CancelGuard& operator=(CancelGuard&&) = delete;

    [[nodiscard]] std::atomic_bool* flag() noexcept {
        return &g_cancel_requested;
    }

private:
#ifdef _WIN32
    bool installed_ = false;
#else
    void (*previous_)(int) = SIG_DFL;
#endif
};

// --- progress ---------------------------------------------------------------

std::string_view phase_name(core::ProgressPhase phase) noexcept {
    switch (phase) {
        case core::ProgressPhase::kPack:
            return "pack";
        case core::ProgressPhase::kExtract:
            return "extract";
        case core::ProgressPhase::kVerify:
            return "verify";
    }
    return "unknown";
}

unsigned percent_of(const core::ProgressEvent& event) noexcept {
    const std::uint64_t total = event.bytes_total != 0 ? event.bytes_total : event.entries_total;
    const std::uint64_t done = event.bytes_total != 0 ? event.bytes_done : event.entries_done;
    if (total == 0) {
        return 0;
    }
    const double ratio = static_cast<double>(done) / static_cast<double>(total);
    const auto percent = static_cast<unsigned>(ratio * 100.0);
    return percent > 100 ? 100 : percent;
}

// Renders core progress as a bar, plain lines or NDJSON on stderr.
class ProgressPrinter {
public:
    ProgressPrinter(ProgressMode mode, CommandKind command, std::ostream& err)
        : mode_(mode), command_(command), err_(err) {}

    [[nodiscard]] std::function<void(const core::ProgressEvent&)> callback() {
        if (mode_ == ProgressMode::kNone) {
            return {};
        }
        return [this](const core::ProgressEvent& event) { handle(event); };
    }

    // A human-readable stage marker for long operations. Emitted only in
    // text/bar modes (stderr); JSON mode stays machine-only and kNone stays
    // silent.
    void stage(std::string_view message) {
        if (mode_ == ProgressMode::kNone || mode_ == ProgressMode::kJson ||
            mode_ == ProgressMode::kAuto) {
            return;
        }
        if (bar_open_) {
            err_ << '\n';
            bar_open_ = false;
        }
        err_ << "dgm: " << message << '\n';
    }

    void finish() {
        if (bar_open_) {
            err_ << '\n';
            bar_open_ = false;
        }
    }

private:
    static std::string_view phase_verb(core::ProgressPhase phase) noexcept {
        switch (phase) {
            case core::ProgressPhase::kPack:
                return "packing";
            case core::ProgressPhase::kExtract:
                return "extracting";
            case core::ProgressPhase::kVerify:
                return "testing";
        }
        return "working";
    }

    static std::string_view entries_label(core::ProgressPhase phase) noexcept {
        switch (phase) {
            case core::ProgressPhase::kPack:
                return "files";
            case core::ProgressPhase::kExtract:
                return "entries";
            case core::ProgressPhase::kVerify:
                return "blocks";
        }
        return "items";
    }

    void handle(const core::ProgressEvent& event) {
        switch (mode_) {
            case ProgressMode::kNone:
            case ProgressMode::kAuto:  // resolved by the caller
                return;
            case ProgressMode::kBar:
                err_ << '\r' << std::setw(3) << percent_of(event) << "% "
                     << format_bytes(event.bytes_done) << '/' << format_bytes(event.bytes_total)
                     << ' ' << phase_verb(event.phase);
                if (event.entries_total != 0) {
                    err_ << ' ' << event.entries_done << '/' << event.entries_total << ' '
                         << entries_label(event.phase);
                }
                err_ << "   " << std::flush;
                bar_open_ = true;
                return;
            case ProgressMode::kPlain:
                err_ << phase_verb(event.phase);
                if (event.entries_total != 0) {
                    err_ << ' ' << event.entries_done << '/' << event.entries_total << ' '
                         << entries_label(event.phase);
                }
                err_ << ' ' << percent_of(event) << "% " << format_bytes(event.bytes_done) << '/'
                     << format_bytes(event.bytes_total) << '\n';
                return;
            case ProgressMode::kJson:
                write_progress_event(err_, command_, event);
                return;
        }
    }

    ProgressMode mode_;
    CommandKind command_;
    std::ostream& err_;
    bool bar_open_ = false;
};

// --- output helpers ---------------------------------------------------------

std::string rfc3339(std::int64_t mtime_ns) {
    std::string text = format_timestamp(mtime_ns);
    if (text.size() == 19) {
        text[10] = 'T';
        text.push_back('Z');
    }
    return text;
}

std::string_view entry_type_name(std::uint8_t type) noexcept {
    switch (type) {
        case 0:
            return "file";
        case 1:
            return "dir";
        case 2:
            return "symlink";
        case 3:
            return "hardlink";
        default:
            return "other";
    }
}

std::string_view os_name(const std::optional<std::uint8_t>& os) noexcept {
    if (!os.has_value()) {
        return "unknown";
    }
    switch (*os) {
        case 0:
            return "unknown";
        case 1:
            return "windows";
        case 2:
            return "posix";
        default:
            return "unknown";
    }
}

void write_list_json(std::ostream& out, std::string_view archive,
                     const std::vector<core::EntryInfo>& entries) {
    std::uint64_t total_size = 0;
    std::uint64_t total_compressed = 0;

    JsonWriter writer;
    writer.begin_object();
    writer.key("schema").value(schema_id("list"));
    writer.key("command").value(machine_name(CommandKind::kList));
    writer.key("archive").value(archive);
    writer.key("entries").begin_array();
    for (const core::EntryInfo& entry : entries) {
        total_size += entry.size;
        total_compressed += entry.compressed;
        writer.begin_object();
        writer.key("path").value(entry.path);
        writer.key("type").value(entry_type_name(entry.type));
        writer.key("size").value(entry.size);
        writer.key("compressed").value(entry.compressed);
        writer.key("mtime");
        if (entry.mtime_ns == 0) {
            writer.null_value();
        } else {
            writer.value(rfc3339(entry.mtime_ns));
        }
        writer.key("attr").value(format_attr(entry.mode, entry.dos_attr));
        writer.end_object();
    }
    writer.end_array();
    writer.key("totals").begin_object();
    writer.key("entries").value(entries.size());
    writer.key("size").value(total_size);
    writer.key("compressed").value(total_compressed);
    writer.end_object();
    writer.end_object();
    out << writer.str() << '\n';
}

void write_test_json(std::ostream& out, std::string_view archive, const core::TestReport& report) {
    JsonWriter writer;
    writer.begin_object();
    writer.key("schema").value(schema_id("test"));
    writer.key("command").value(machine_name(CommandKind::kTest));
    writer.key("archive").value(archive);
    writer.key("status").value(report.checksums_complete ? "ok" : "incomplete");
    writer.key("ok").value(true);
    writer.key("blocks_checked").value(report.blocks_checked);
    writer.key("blocks_unverified").value(report.blocks_unverified);
    writer.key("bytes_checked").value(report.bytes_checked);
    writer.key("checksums_complete").value(report.checksums_complete);
    // Entropy backend counters: a GPU run is visible here (backend name and
    // accelerated work), so a silent CPU fallback cannot look accelerated.
    writer.key("entropy").begin_object();
    writer.key("rans_backend").value(report.rans_backend);
    writer.key("rans_accelerated_calls").value(report.rans_accelerated_calls);
    writer.key("dglz2_backend").value(report.dglz2_backend);
    writer.key("dglz2_accelerated_blocks").value(report.dglz2_accelerated_blocks);
    writer.key("vram_budget_bytes").value(report.vram_budget_bytes);
    writer.end_object();
    writer.end_object();
    out << writer.str() << '\n';
}

void write_info_json(std::ostream& out, std::string_view archive, const core::ArchiveInfo& info) {
    JsonWriter writer;
    writer.begin_object();
    writer.key("schema").value(schema_id("info"));
    writer.key("command").value(machine_name(CommandKind::kInfo));
    writer.key("archive").value(archive);
    writer.key("format_version").value(info.format_version);
    writer.key("min_reader_version").value(info.min_reader_version);
    writer.key("creator_name");
    if (info.creator_name.has_value()) {
        writer.value(*info.creator_name);
    } else {
        writer.null_value();
    }
    writer.key("creator_version");
    if (info.creator_version.has_value()) {
        writer.value(*info.creator_version);
    } else {
        writer.null_value();
    }
    writer.key("compression_mode");
    if (info.compression_mode.has_value()) {
        writer.value(*info.compression_mode);
    } else {
        writer.null_value();
    }
    writer.key("os").value(os_name(info.os));
    writer.key("created");
    if (info.created_ns.has_value()) {
        writer.value(rfc3339(*info.created_ns));
    } else {
        writer.null_value();
    }
    writer.key("blocks").value(info.block_count);
    writer.key("entries").value(info.entry_count);
    writer.key("files").value(info.file_count);
    writer.key("dirs").value(info.dir_count);
    writer.key("others").value(info.other_count);
    writer.key("size").value(info.total_size_original);
    writer.key("compressed_size").value(info.total_size_payload);
    writer.key("solid").value(info.solid);
    writer.key("streamed").value(info.streamed);
    writer.key("block_alignment").value(info.block_alignment);
    writer.key("default_block_size").value(info.default_block_size);
    writer.key("codecs").begin_array();
    for (const core::CodecSummary& codec : info.codecs) {
        writer.begin_object();
        writer.key("id").value(codec.codec_id);
        writer.key("name").value(codec.name);
        writer.key("version").value(static_cast<unsigned>(codec.version));
        writer.end_object();
    }
    writer.end_array();
    writer.end_object();
    out << writer.str() << '\n';
}

// Human-readable form of the requested device selection. The selector as
// typed wins over the derived form, so `--device=gpu --cpu-fallback` still
// reports "gpu" instead of collapsing to "auto".
std::string describe_device(const Options& options) {
    const core::ResourceLimits& resources = options.resources;
    if (options.device_selector.has_value()) {
        return *options.device_selector;
    }
    if (!resources.device.has_value()) {
        return resources.allow_cpu_fallback ? "auto" : "gpu";
    }
    if (*resources.device < 0) {
        return "cpu";
    }
    return "gpu:" + std::to_string(*resources.device);
}

void write_tool_info_json(std::ostream& out, const Options& options) {
    const core::ResourceLimits& resources = options.resources;
    JsonWriter writer;
    writer.begin_object();
    writer.key("schema").value(schema_id("info"));
    writer.key("command").value(machine_name(CommandKind::kInfo));
    writer.key("archive").null_value();
    writer.key("tool").begin_object();
    writer.key("name").value(kProjectName);
    writer.key("version").value(kVersion);
    writer.key("cuda").value(DIGAMMA_CUDA_ENABLED != 0);
    writer.end_object();
    writer.key("resources").begin_object();
    writer.key("device").value(describe_device(options));
    writer.key("cpu_fallback").value(resources.allow_cpu_fallback);
    writer.key("vram_bytes");
    if (resources.vram_bytes.has_value()) {
        writer.value(*resources.vram_bytes);
    } else {
        writer.null_value();
    }
    writer.end_object();
    writer.end_object();
    out << writer.str() << '\n';
}

void write_add_json(std::ostream& out, std::string_view archive, const std::vector<std::string>& operands) {
    JsonWriter writer;
    writer.begin_object();
    writer.key("schema").value(schema_id("add"));
    writer.key("command").value(machine_name(CommandKind::kAdd));
    writer.key("archive").value(archive);
    writer.key("items").begin_array();
    for (std::size_t index = 1; index < operands.size(); ++index) {
        writer.value(operands[index]);
    }
    writer.end_array();
    writer.key("ok").value(true);
    writer.end_object();
    out << writer.str() << '\n';
}

void write_extract_json(std::ostream& out, CommandKind command, std::string_view archive,
                        std::string_view out_dir) {
    JsonWriter writer;
    writer.begin_object();
    writer.key("schema").value(schema_id("extract"));
    writer.key("command").value(machine_name(command));
    writer.key("archive").value(archive);
    writer.key("out_dir").value(out_dir);
    writer.key("ok").value(true);
    writer.end_object();
    out << writer.str() << '\n';
}

void write_info_text(std::ostream& out, const core::ArchiveInfo& info) {
    out << "format version: " << info.format_version << " (min reader " << info.min_reader_version << ")\n";
    if (info.created_ns.has_value()) {
        out << "created: " << format_timestamp(*info.created_ns) << '\n';
    }
    if (info.creator_name.has_value()) {
        out << "creator: " << *info.creator_name;
        if (info.creator_version.has_value()) {
            out << ' ' << *info.creator_version;
        }
        out << '\n';
    }
    if (info.compression_mode.has_value()) {
        out << "compression mode: " << *info.compression_mode << '\n';
    }
    out << "os: " << os_name(info.os) << '\n';
    out << "entries: " << info.entry_count << " (" << info.file_count << " files, " << info.dir_count
        << " dirs, " << info.other_count << " other)\n";
    out << "blocks: " << info.block_count << '\n';
    out << "size: " << info.total_size_original << " bytes (" << info.total_size_payload
        << " compressed)\n";
    out << "solid: " << (info.solid ? "yes" : "no") << '\n';
    out << "block alignment: " << info.block_alignment << '\n';
    out << "default block size: " << info.default_block_size << '\n';
    out << "codecs:";
    if (info.codecs.empty()) {
        out << " none\n";
    } else {
        out << '\n';
        for (const core::CodecSummary& codec : info.codecs) {
            std::ostringstream id;
            id << "0x" << std::hex << std::nouppercase << std::setfill('0') << std::setw(2)
               << codec.codec_id;
            out << "  codec " << codec.name << " (id " << id.str() << ", params "
                << codec.params.size() << " B)\n";
        }
    }
}

std::vector<std::string> include_patterns(const ParsedArgs& args) {
    std::vector<std::string> patterns = args.options.includes;
    for (std::size_t index = 1; index < args.operands.size(); ++index) {
        patterns.push_back(args.operands[index]);
    }
    return patterns;
}

bool matches_any(const std::vector<std::string>& patterns, std::string_view path) {
    for (const std::string& pattern : patterns) {
        if (digamma::fs::wildcard_match(pattern, path)) {
            return true;
        }
    }
    return false;
}

bool entry_selected(std::string_view path, const std::vector<std::string>& includes,
                    const std::vector<std::string>& excludes) {
    if (!includes.empty() && !matches_any(includes, path)) {
        return false;
    }
    return !matches_any(excludes, path);
}

std::vector<std::string> table_row(const core::EntryInfo& entry) {
    std::string date;
    std::string time;
    if (entry.mtime_ns != 0) {
        const std::string timestamp = format_timestamp(entry.mtime_ns);
        date = timestamp.substr(0, 10);
        time = timestamp.substr(11);
    }
    return {date, time, format_attr(entry.mode, entry.dos_attr), std::to_string(entry.size),
            std::to_string(entry.compressed), entry.path};
}

// --- session ----------------------------------------------------------------

// Applies --max-decode-memory to the process-wide codec default for the
// duration of one run_cli call (the tests call run_cli repeatedly in one
// process, so the previous value is restored).
class DecodeMemoryGuard {
public:
    explicit DecodeMemoryGuard(std::optional<std::uint64_t> limit)
        : previous_(codec::decode_memory_limit()) {
        if (limit.has_value()) {
            codec::set_decode_memory_limit(*limit);
        }
    }
    ~DecodeMemoryGuard() {
        codec::set_decode_memory_limit(previous_);
    }
    DecodeMemoryGuard(const DecodeMemoryGuard&) = delete;
    DecodeMemoryGuard& operator=(const DecodeMemoryGuard&) = delete;

private:
    std::uint64_t previous_;
};

struct Session {
    std::ostream& out;
    std::ostream& err;
    std::istream& in;
    bool json = false;
    bool quiet = false;
    ProgressMode progress = ProgressMode::kNone;
    std::atomic_bool* cancel = nullptr;
};

ExitCode report_core_error(Session& session, const core::Status& status) {
    const ExitCode code = exit_code_for(status.code());
    std::string message = status.message();
    if (message.empty()) {
        message = core::to_string(status.code());
    }
    write_error(session.err, session.json, machine_name(status.code()), message, code);
    return code;
}

ExitCode not_implemented(Session& session, CommandKind command) {
    write_error(session.err, session.json, "not_implemented",
                std::string(machine_name(command)) + ": not implemented yet", ExitCode::kFatal);
    return ExitCode::kFatal;
}

// --- commands ---------------------------------------------------------------

ExitCode run_add(const ParsedArgs& args, Session& session) {
    const std::string& archive = args.operands.front();

    std::vector<std::filesystem::path> items;
    items.reserve(args.operands.size() - 1);
    for (std::size_t index = 1; index < args.operands.size(); ++index) {
        items.push_back(native_path(args.operands[index]));
    }

    core::AddOptions options;
    options.compression = compression_from_level(args.options.level);
    if (args.options.codec.has_value()) {
        // validate() resolved and checked the name already.
        options.codec = core::codec_id_by_name(*args.options.codec);
    }
    options.block_alignment = args.options.block_alignment;
    options.block_size = args.options.block_size;
    options.threads = thread_count(args.options);

    ProgressPrinter progress(session.progress, args.command, session.err);
    options.progress = progress.callback();
    options.cancel = session.cancel;
    options.resources = args.options.resources;

    progress.stage("scanning inputs...");
    const core::Result<void> result = core::create_archive(native_path(archive), items, options);
    progress.finish();
    if (!result.ok()) {
        return report_core_error(session, result.status());
    }

    if (session.json) {
        write_add_json(session.out, archive, args.operands);
    } else if (!session.quiet) {
        session.err << "dgm: added " << items.size() << " item(s) to '" << archive << "'\n";
    }
    return ExitCode::kOk;
}

ExitCode run_extract(const ParsedArgs& args, Session& session, bool strip_paths) {
    const std::string& archive = args.operands.front();
    const std::string out_dir = args.options.output_dir.value_or(".");

    OverwriteMode mode = args.options.overwrite;
    if (mode == OverwriteMode::kAsk) {
        const ValidationResult resolved =
            resolve_ask_overwrite(mode, is_tty(0), session.in, session.err);
        if (!resolved.ok()) {
            write_error(session.err, session.json, machine_name(resolved.error), resolved.message,
                        exit_code_for(resolved.error));
            return exit_code_for(resolved.error);
        }
    }

    core::ExtractOptions options;
    options.out_dir = native_path(out_dir);
    options.overwrite = core_overwrite(mode);
    options.strip_paths = strip_paths;
    options.includes = include_patterns(args);
    options.excludes = args.options.excludes;
    options.strict_checksums = args.options.strict_checksums;
    options.threads = thread_count(args.options);

    ProgressPrinter progress(session.progress, args.command, session.err);
    options.progress = progress.callback();
    options.cancel = session.cancel;
    options.resources = args.options.resources;

    progress.stage("opening archive...");
    const core::Result<void> result = core::extract_archive(native_path(archive), options);
    progress.finish();
    if (!result.ok()) {
        return report_core_error(session, result.status());
    }
    if (!result.status().message().empty()) {
        print_warning(session.err, result.status().message());
    }

    if (session.json) {
        write_extract_json(session.out, args.command, archive, out_dir);
    } else if (!session.quiet) {
        session.err << "dgm: extracted '" << archive << "' to '" << out_dir << "'\n";
    }
    return ExitCode::kOk;
}

ExitCode run_list(const ParsedArgs& args, Session& session) {
    const std::string& archive = args.operands.front();
    const core::Result<std::vector<core::EntryInfo>> result = core::list_archive(native_path(archive));
    if (!result.ok()) {
        return report_core_error(session, result.status());
    }

    const std::vector<std::string> includes = include_patterns(args);
    std::vector<core::EntryInfo> entries;
    entries.reserve(result.value().size());
    for (const core::EntryInfo& entry : result.value()) {
        if (entry_selected(entry.path, includes, args.options.excludes)) {
            entries.push_back(entry);
        }
    }

    if (session.json) {
        write_list_json(session.out, archive, entries);
    } else {
        std::vector<std::vector<std::string>> rows;
        rows.reserve(entries.size());
        std::uint64_t total_size = 0;
        std::uint64_t total_compressed = 0;
        for (const core::EntryInfo& entry : entries) {
            rows.push_back(table_row(entry));
            total_size += entry.size;
            total_compressed += entry.compressed;
        }
        const std::vector<std::string> totals = {
            "", "", "", std::to_string(total_size), std::to_string(total_compressed),
            std::to_string(entries.size()) + (entries.size() == 1 ? " entry" : " entries")};
        session.out << format_listing_table(rows, totals) << '\n';
    }
    return ExitCode::kOk;
}

ExitCode run_test(const ParsedArgs& args, Session& session) {
    const std::string& archive = args.operands.front();

    core::TestOptions options;
    options.strict_checksums = args.options.strict_checksums;
    ProgressPrinter progress(session.progress, args.command, session.err);
    options.progress = progress.callback();
    options.cancel = session.cancel;
    options.resources = args.options.resources;

    progress.stage("opening archive...");
    const core::Result<core::TestReport> result =
        core::test_archive_report(native_path(archive), options);
    progress.finish();
    if (!result.ok()) {
        return report_core_error(session, result.status());
    }

    const core::TestReport& report = result.value();
    if (session.json) {
        write_test_json(session.out, archive, report);
    } else {
        if (!session.quiet) {
            session.err << "Checked " << report.blocks_checked
                        << (report.blocks_checked == 1 ? " block" : " blocks") << " ("
                        << format_bytes(report.bytes_checked) << ')';
            if (report.blocks_unverified > 0) {
                session.err << ", " << report.blocks_unverified
                            << (report.blocks_unverified == 1 ? " block" : " blocks")
                            << " not verified (unsupported checksum algorithm)";
            }
            session.err << '\n';
            // Only when an accelerator was actually used: the default CPU
            // output stays unchanged.
            if (report.rans_accelerated_calls > 0 || report.dglz2_accelerated_blocks > 0) {
                session.err << "entropy: rans " << report.rans_backend << " ("
                            << report.rans_accelerated_calls << " call(s)), dglz2 "
                            << report.dglz2_backend << " (" << report.dglz2_accelerated_blocks
                            << " accelerated block(s)), vram budget "
                            << format_bytes(report.vram_budget_bytes) << '\n';
            }
        }
        // Warnings are diagnostics, not decoration: they are printed even with
        // -q, like run_extract does.
        if (!report.checksums_complete) {
            std::string message;
            if (report.blocks_unverified > 0) {
                message = std::to_string(report.blocks_unverified) +
                          (report.blocks_unverified == 1 ? " block" : " blocks") +
                          " not verified (unsupported checksum algorithm)";
            } else if (!result.status().message().empty()) {
                message = result.status().message();
            }
            if (!message.empty()) {
                print_warning(session.err, message);
            }
        }
    }
    return ExitCode::kOk;
}

ExitCode run_info(const ParsedArgs& args, Session& session) {
    if (args.operands.empty()) {
        if (session.json) {
            write_tool_info_json(session.out, args.options);
        } else {
            session.out << "dgm " << kVersion << " (" << kProjectName << ")\n";
#ifdef NDEBUG
            session.out << "build: release\n";
#else
            session.out << "build: debug\n";
#endif
            session.out << "CUDA support: " << (DIGAMMA_CUDA_ENABLED != 0 ? "enabled" : "disabled")
                        << '\n';
            session.out << "commands: a x e l t u d i h (run 'dgm --help' for details)\n";
            session.out << "resources: device " << describe_device(args.options)
                        << ", cpu-fallback "
                        << (args.options.resources.allow_cpu_fallback ? "yes" : "no")
                        << ", vram-limit "
                        << (args.options.resources.vram_bytes.has_value()
                                ? format_bytes(*args.options.resources.vram_bytes)
                                : std::string("none"))
                        << '\n';
        }
        return ExitCode::kOk;
    }

    const std::string& archive = args.operands.front();
    const core::Result<core::ArchiveInfo> result = core::inspect_archive(native_path(archive));
    if (!result.ok()) {
        return report_core_error(session, result.status());
    }

    if (session.json) {
        write_info_json(session.out, archive, result.value());
    } else {
        write_info_text(session.out, result.value());
    }
    return ExitCode::kOk;
}

}  // namespace

// --- error mapping ----------------------------------------------------------

ExitCode exit_code_for(core::CoreError error) noexcept {
    switch (error) {
        case core::CoreError::kOk:
            return ExitCode::kOk;
        case core::CoreError::kChecksumMismatch:
            return ExitCode::kIntegrity;
        case core::CoreError::kInterrupted:
            return ExitCode::kInterrupted;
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
        case core::CoreError::kOutOfMemory:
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
        case core::CoreError::kInterrupted:
            return "interrupted";
        case core::CoreError::kOutOfMemory:
            return "out_of_memory";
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

// --- validation -------------------------------------------------------------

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

    if (options.stdin_data && !capabilities->supports_stdin) {
        return make_validation_error(ParseError::kInvalidValue, "option '-si' is not supported yet");
    }
    if (capabilities->requires_archive && args.operands.empty()) {
        return make_validation_error(ParseError::kMissingValue,
                                     "command '" + command + "' requires an archive path");
    }
    if (args.command == CommandKind::kAdd && args.operands.size() < 2) {
        return make_validation_error(ParseError::kMissingValue,
                                     "command 'add' requires at least one item");
    }
    if ((!options.excludes.empty() || !options.includes.empty()) && !capabilities->supports_filters) {
        return make_validation_error(ParseError::kInvalidValue,
                                     "filters (-x/-i) are not supported by command '" + command + "'");
    }
    if (options.password.has_value() && !capabilities->supports_password) {
        return make_validation_error(ParseError::kInvalidValue, "password support not implemented yet");
    }
    if (options.codec.has_value()) {
        if (!capabilities->supports_codec) {
            return make_validation_error(ParseError::kInvalidValue,
                                         "option '--codec' is not supported by command '" + command + "'");
        }
        const std::optional<std::uint16_t> codec_id = core::codec_id_by_name(*options.codec);
        if (!codec_id.has_value()) {
            return make_validation_error(ParseError::kInvalidValue,
                                         "unknown codec '" + *options.codec + "' (expected " +
                                             core::codec_name_list() + ")");
        }
        if (!core::codec_available_for_writing(*codec_id)) {
            return make_validation_error(ParseError::kInvalidValue,
                                         "codec '" + *options.codec + "' is not available in this build");
        }
    }
    if (options.threads.has_value() && !capabilities->supports_threads) {
        return make_validation_error(ParseError::kInvalidValue,
                                     "option '-mmt=N' is not supported by command '" + command + "'");
    }
    if (options.resources_requested && !capabilities->supports_resources) {
        return make_validation_error(
            ParseError::kInvalidValue,
            "options --device/--gpu-max-memory/--cpu-fallback are not supported by command '" +
                command + "'");
    }
    if (options.stdout_output && !capabilities->supports_stdout) {
        return make_validation_error(ParseError::kInvalidValue, "option '-so' is not supported yet");
    }
    if (options.overwrite != OverwriteMode::kAsk && !capabilities->supports_overwrite) {
        return make_validation_error(ParseError::kInvalidValue,
                                     "option '--overwrite' is not supported by command '" + command + "'");
    }
    if (options.dry_run && !capabilities->supports_dry_run) {
        return make_validation_error(ParseError::kInvalidValue, "option '--dry-run' is not supported yet");
    }
    if (options.strict_checksums && !capabilities->supports_strict_checksums) {
        return make_validation_error(
            ParseError::kInvalidValue,
            "option '--strict-checksums' is not supported by command '" + command + "'");
    }
    if (core::validate(options.resources) != core::ResourceError::kOk) {
        return make_validation_error(ParseError::kInvalidValue, "invalid resource limits");
    }
    return {};
}

// --- platform helpers -------------------------------------------------------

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

// --- overwrite prompt -------------------------------------------------------

std::optional<OverwriteMode> parse_overwrite_answer(std::string_view answer) {
    const auto is_space = [](char character) {
        return std::isspace(static_cast<unsigned char>(character)) != 0;
    };
    while (!answer.empty() && is_space(answer.front())) {
        answer.remove_prefix(1);
    }
    while (!answer.empty() && is_space(answer.back())) {
        answer.remove_suffix(1);
    }

    std::string lower;
    lower.reserve(answer.size());
    for (const char character : answer) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(character))));
    }

    if (lower == "y" || lower == "yes" || lower == "a" || lower == "all") {
        return OverwriteMode::kAll;
    }
    if (lower == "n" || lower == "no" || lower == "s" || lower == "skip") {
        return OverwriteMode::kSkip;
    }
    if (lower == "r" || lower == "rename") {
        return OverwriteMode::kRename;
    }
    return std::nullopt;
}

ValidationResult resolve_ask_overwrite(OverwriteMode& mode, bool interactive, std::istream& in,
                                       std::ostream& err) {
    if (mode != OverwriteMode::kAsk) {
        return {};
    }
    if (!interactive) {
        return make_validation_error(
            ParseError::kInvalidValue,
            "overwrite mode 'ask' needs a terminal; pass -y or --overwrite=<mode>");
    }

    err << "overwrite existing files? [y]es/[n]o/[a]ll/[s]kip/[r]ename: " << std::flush;
    std::string answer;
    if (!std::getline(in, answer)) {
        return make_validation_error(ParseError::kInvalidValue,
                                     "no answer to the overwrite prompt");
    }
    const std::optional<OverwriteMode> parsed = parse_overwrite_answer(answer);
    if (!parsed.has_value()) {
        return make_validation_error(ParseError::kInvalidValue,
                                     "invalid answer '" + answer + "' to the overwrite prompt");
    }
    mode = *parsed;
    return {};
}

// --- progress events --------------------------------------------------------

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

void write_progress_event(std::ostream& err, CommandKind command, const core::ProgressEvent& event) {
    JsonWriter writer;
    writer.begin_object();
    writer.key("schema").value(schema_id("progress"));
    writer.key("event").value("progress");
    writer.key("command").value(machine_name(command));
    writer.key("phase").value(phase_name(event.phase));
    writer.key("entries_done").value(event.entries_done);
    writer.key("entries_total").value(event.entries_total);
    writer.key("bytes_done").value(event.bytes_done);
    writer.key("bytes_total").value(event.bytes_total);
    writer.key("block_index").value(event.block_index);
    writer.end_object();
    err << writer.str() << '\n';
}

// --- error output -----------------------------------------------------------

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

// --- entry point ------------------------------------------------------------

ExitCode run_cli(std::span<const std::string> argv, std::ostream& out, std::ostream& err) {
    return run_cli(argv, std::cin, out, err);
}

ExitCode run_cli(std::span<const std::string> argv, std::istream& in, std::ostream& out,
                 std::ostream& err) {
    // Hoisted out of the try block so the catch-all can still answer in the
    // requested format: a JSON run must emit dgm.error/1 and, when the JSON
    // progress stream was started, its dgm.progress/1 finish event.
    bool json = false;
    bool progress_json = false;
    bool progress_started = false;
    CommandKind command = CommandKind::kNone;
    try {
        const ParseResult parsed = parse(argv);
        json = parsed.args.options.json;
        command = parsed.args.command;

        // A parse error wins over everything except an explicit --help that
        // was already parsed.
        if (!parsed.ok() && !parsed.args.show_help) {
            write_error(err, json, machine_name(parsed.error), parsed.message,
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
            write_error(err, json, machine_name(validation.error), validation.message,
                        exit_code_for(validation.error));
            // The help text is a human aid: never mix it into machine output.
            if (validation.error == ParseError::kNoCommand && !json) {
                print_help(err);
            }
            return exit_code_for(validation.error);
        }

        const ProgressMode progress =
            resolve_progress_mode(parsed.args.options.progress, is_tty(2));
        progress_json = progress == ProgressMode::kJson;

        // --max-decode-memory applies to every DGLZ2 decode of this process
        // until the command returns (the core layer has no per-operation
        // option for it yet).
        const DecodeMemoryGuard decode_memory(parsed.args.options.max_decode_memory);

        Session session{out, err, in, json, parsed.args.options.quiet > parsed.args.options.verbose,
                        progress, nullptr};
        CancelGuard cancel;
        session.cancel = cancel.flag();

        if (progress_json) {
            write_progress_event(err, "start", command);
            progress_started = true;
        }

        ExitCode code = ExitCode::kFatal;
        switch (command) {
            case CommandKind::kNone:
                code = ExitCode::kUsage;
                break;
            case CommandKind::kAdd:
                code = run_add(parsed.args, session);
                break;
            case CommandKind::kExtract:
                code = run_extract(parsed.args, session, false);
                break;
            case CommandKind::kExtractFlat:
                code = run_extract(parsed.args, session, true);
                break;
            case CommandKind::kList:
                code = run_list(parsed.args, session);
                break;
            case CommandKind::kTest:
                code = run_test(parsed.args, session);
                break;
            case CommandKind::kInfo:
                code = run_info(parsed.args, session);
                break;
            case CommandKind::kUpdate:
            case CommandKind::kDelete:
                code = not_implemented(session, command);
                break;
        }

        if (progress_json) {
            write_progress_event(err, "finish", command, code);
        }
        return code;
    } catch (const std::exception& error) {
        write_error(err, json, "internal_error", error.what(), ExitCode::kFatal);
        if (progress_started) {
            write_progress_event(err, "finish", command, ExitCode::kFatal);
        }
        return ExitCode::kFatal;
    } catch (...) {
        write_error(err, json, "internal_error", "unexpected failure", ExitCode::kFatal);
        if (progress_started) {
            write_progress_event(err, "finish", command, ExitCode::kFatal);
        }
        return ExitCode::kFatal;
    }
}

}  // namespace digamma::cli
