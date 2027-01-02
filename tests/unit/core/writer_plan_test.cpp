#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#include <aclapi.h>
#include <windows.h>
#else
#include <sys/stat.h>
#endif

#include "writer_plan.hpp"
#include "digamma/format/toc.hpp"
#include "test.hpp"

using digamma::core::CoreError;
using digamma::core::detail::FileBlockPlan;
using digamma::core::detail::PlannedBlock;
using digamma::core::detail::SourceRange;
using digamma::core::detail::kMaxSourceSnapshotSize;
using digamma::core::detail::is_trusted_snapshot_root;
using digamma::core::detail::plan_png_source_file;
using digamma::core::detail::kPlannedReadChunkSize;
using digamma::core::detail::read_and_commit_planned_range;
using digamma::core::detail::snapshot_source_file;
using digamma::core::detail::validate_file_block_plan;

namespace {

class TempDir {
public:
    TempDir() {
        static std::atomic<std::uint64_t> counter{0};
        const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("digamma-writer-plan-test-" + std::to_string(ticks) + "-" +
                 std::to_string(counter.fetch_add(1)));
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

std::vector<std::filesystem::path> snapshot_directory_names() {
    std::vector<std::filesystem::path> names;
    const std::filesystem::path temp = std::filesystem::temp_directory_path();
    const auto prefix = std::filesystem::path("digamma-source-snapshot-").native();
    for (const std::filesystem::directory_entry& entry :
         std::filesystem::directory_iterator(temp)) {
        if (entry.is_directory() && entry.path().filename().native().starts_with(prefix)) {
            names.push_back(entry.path().filename());
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

// Strict "no leak of our own snapshot dirs": every snapshot directory present
// after the operation must have existed before it. We compare name sets (not a
// count) so a leaked dir is detected even if an unrelated process removed some
// other snapshot dir in the same window. Concurrent creation of unrelated
// digamma-source-snapshot-* dirs by other processes may still race this check,
// but these tests run as isolated ctest cases and the window is narrow.
void require_no_new_snapshot_directories(
    const std::vector<std::filesystem::path>& before,
    const std::vector<std::filesystem::path>& after) {
    for (const auto& name : after) {
        if (!std::binary_search(before.begin(), before.end(), name)) {
            digamma::test::fail(__FILE__, __LINE__,
                                "no leaked snapshot directory",
                                name.string());
        }
    }
}

#ifdef _WIN32
bool has_restricted_snapshot_acl(const std::filesystem::path& path) {
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    const DWORD security_error =
        GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr,
                              nullptr, &dacl, nullptr, &descriptor);
    if (security_error != ERROR_SUCCESS) {
        return false;
    }

    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    bool restricted =
        GetSecurityDescriptorControl(descriptor, &control, &revision) != 0 &&
        (control & SE_DACL_PROTECTED) != 0 && dacl != nullptr;

    HANDLE token = nullptr;
    if (restricted && OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        DWORD token_size = 0;
        GetTokenInformation(token, TokenUser, nullptr, 0, &token_size);
        std::vector<std::byte> token_data(token_size);
        restricted =
            token_size != 0 &&
            GetTokenInformation(token, TokenUser, token_data.data(), token_size, &token_size) != 0;
        CloseHandle(token);

        if (restricted) {
            const auto* token_user = reinterpret_cast<const TOKEN_USER*>(token_data.data());
            bool has_current_user = false;
            for (DWORD index = 0; index < dacl->AceCount; ++index) {
                void* raw_ace = nullptr;
                if (!GetAce(dacl, index, &raw_ace)) {
                    restricted = false;
                    break;
                }
                const auto* header = static_cast<const ACE_HEADER*>(raw_ace);
                if (header->AceType != ACCESS_ALLOWED_ACE_TYPE) {
                    // This test ACL only expects ordinary allow ACEs. Reject
                    // unfamiliar ACEs rather than accidentally treating a
                    // granting ACE type as harmless.
                    restricted = false;
                    break;
                }
                const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(raw_ace);
                PSID sid = const_cast<DWORD*>(&ace->SidStart);
                if (EqualSid(sid, token_user->User.Sid)) {
                    has_current_user = true;
                } else if (!IsWellKnownSid(sid, WinLocalSystemSid)) {
                    restricted = false;
                    break;
                }
            }
            restricted = restricted && has_current_user;
        }
    } else {
        restricted = false;
    }

    LocalFree(descriptor);
    return restricted;
}
#endif

}  // namespace

TEST(snapshot_temp_root_trust_policy) {
    // An owner-private directory is safe even without the sticky bit.
    REQUIRE(is_trusted_snapshot_root(1000, 1000, false, false));
    REQUIRE(!is_trusted_snapshot_root(1000, 1000, true, false));

    // /tmp-style roots are trusted when owned by root and sticky.
    REQUIRE(is_trusted_snapshot_root(0, 1000, true, true));
    REQUIRE(is_trusted_snapshot_root(0, 1000, false, true));
    REQUIRE(!is_trusted_snapshot_root(0, 1000, true, false));
    REQUIRE(!is_trusted_snapshot_root(0, 1000, false, false));

    // A sticky directory owned by this process is also trusted.
    REQUIRE(is_trusted_snapshot_root(1000, 1000, true, true));

    // Sticky directories owned by an unrelated, untrusted user are unsafe.
    REQUIRE(!is_trusted_snapshot_root(2000, 1000, true, true));
    REQUIRE(!is_trusted_snapshot_root(2000, 1000, false, true));
    REQUIRE(!is_trusted_snapshot_root(2000, 1000, false, false));
}

TEST(file_block_plan_validates_ordered_full_coverage) {
    FileBlockPlan plan;
    plan.file_sizes = {5, 3};
    plan.blocks = {
        PlannedBlock{{SourceRange{0, 0, 2}, SourceRange{1, 0, 3}}, {std::byte{0x11}}},
        PlannedBlock{{SourceRange{0, 2, 3}}, {std::byte{0x22}, std::byte{0x33}}},
    };
    REQUIRE(validate_file_block_plan(plan).ok());

    plan.blocks[1].ranges[0].offset = 3;  // gap
    REQUIRE_EQ(validate_file_block_plan(plan).error(), CoreError::kInvalidArgument);
    plan.blocks[1].ranges[0].offset = 1;  // overlap / out of order
    REQUIRE_EQ(validate_file_block_plan(plan).error(), CoreError::kInvalidArgument);
}

TEST(file_block_plan_rejects_bad_ranges) {
    FileBlockPlan plan;
    plan.file_sizes = {4};
    plan.blocks = {PlannedBlock{{SourceRange{0, 0, 2}}, {}}};
    REQUIRE_EQ(validate_file_block_plan(plan).error(), CoreError::kInvalidArgument);  // uncovered

    plan.blocks = {PlannedBlock{{SourceRange{0, 0, 2}, SourceRange{1, 0, 2}}, {}}};
    REQUIRE_EQ(validate_file_block_plan(plan).error(), CoreError::kInvalidArgument);  // bad file index

    plan.file_sizes = {2};
    plan.blocks = {PlannedBlock{{SourceRange{0, 0, 0}}, {}}};
    REQUIRE_EQ(validate_file_block_plan(plan).error(), CoreError::kInvalidArgument);  // empty range

    plan.blocks = {PlannedBlock{}};
    REQUIRE_EQ(validate_file_block_plan(plan).error(), CoreError::kInvalidArgument);  // empty block

    plan.file_sizes.clear();
    plan.blocks.clear();
    REQUIRE(validate_file_block_plan(plan).ok());
}

TEST(file_block_plan_enforces_256_mib_block_limit) {
    constexpr std::uint64_t kLimit = 256ULL * 1024 * 1024;
    FileBlockPlan plan;
    plan.file_sizes = {kLimit};
    plan.blocks = {PlannedBlock{{SourceRange{0, 0, kLimit}}, {}}};
    REQUIRE(validate_file_block_plan(plan).ok());

    plan.file_sizes = {kLimit + 1};
    plan.blocks = {PlannedBlock{{SourceRange{0, 0, kLimit + 1}}, {}}};
    REQUIRE_EQ(validate_file_block_plan(plan).error(), CoreError::kTooLarge);

    plan.file_sizes = {kLimit, 1};
    plan.blocks = {
        PlannedBlock{{SourceRange{0, 0, kLimit}, SourceRange{1, 0, 1}}, {}}};
    REQUIRE_EQ(validate_file_block_plan(plan).error(), CoreError::kTooLarge);
}

TEST(source_snapshot_preserves_bytes_and_cleans_up) {
    TempDir temp;
    const std::filesystem::path source = temp.path() / "source.bin";
    std::string contents(190 * 1024 + 17, '\0');
    for (std::size_t index = 0; index < contents.size(); ++index) {
        contents[index] = static_cast<char>((index * 37u) & 0xffu);
    }
    {
        std::ofstream output(source, std::ios::binary | std::ios::trunc);
        output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        REQUIRE(static_cast<bool>(output));
    }

    std::filesystem::path spool;
    {
        auto result = snapshot_source_file(source);
        REQUIRE(result.ok());
        spool = result.value().path();
        REQUIRE_EQ(result.value().size(), static_cast<std::uint64_t>(contents.size()));
        std::ifstream input(spool, std::ios::binary);
        const std::string copied(std::istreambuf_iterator<char>(input), {});
        REQUIRE_EQ(copied, contents);
        REQUIRE(std::filesystem::exists(spool));
    }
    REQUIRE(!std::filesystem::exists(spool));
    REQUIRE(!std::filesystem::exists(spool.parent_path()));
}

TEST(source_snapshot_spool_is_private) {
    TempDir temp;
    const std::filesystem::path source = temp.path() / "source.bin";
    {
        std::ofstream output(source, std::ios::binary);
        output << "private snapshot";
        REQUIRE(static_cast<bool>(output));
    }

    auto result = snapshot_source_file(source);
    REQUIRE(result.ok());
    const std::filesystem::path spool = result.value().path();

#ifdef _WIN32
    REQUIRE(std::filesystem::equivalent(spool.parent_path().parent_path(),
                                        std::filesystem::temp_directory_path()));
    REQUIRE(has_restricted_snapshot_acl(spool.parent_path()));
    REQUIRE(has_restricted_snapshot_acl(spool));
#else
    const auto directory_permissions =
        std::filesystem::status(spool.parent_path()).permissions() & std::filesystem::perms::all;
    const auto file_permissions =
        std::filesystem::status(spool).permissions() & std::filesystem::perms::all;
    REQUIRE_EQ(directory_permissions, std::filesystem::perms::owner_all);
    REQUIRE_EQ(file_permissions,
               std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
#endif
}

TEST(source_snapshot_cleans_up_on_failure_and_cancellation) {
    TempDir temp;
    const auto before = snapshot_directory_names();

    const auto missing = snapshot_source_file(temp.path() / "missing.bin");
    REQUIRE(!missing.ok());
    REQUIRE_EQ(missing.error(), CoreError::kIoError);
    require_no_new_snapshot_directories(before, snapshot_directory_names());

    const std::filesystem::path source = temp.path() / "source.bin";
    {
        std::ofstream output(source, std::ios::binary);
        output << "snapshot content";
    }
    std::atomic_bool cancel{true};
    const auto cancelled = snapshot_source_file(source, &cancel);
    REQUIRE(!cancelled.ok());
    REQUIRE_EQ(cancelled.error(), CoreError::kInterrupted);
    require_no_new_snapshot_directories(before, snapshot_directory_names());
}

TEST(png_planning_cancellation_aborts_and_snapshot_raii_removes_spool) {
    TempDir temp;
    const std::filesystem::path source = temp.path() / "source.png";
    {
        std::ofstream output(source, std::ios::binary);
        output << "snapshot content";
        REQUIRE(static_cast<bool>(output));
    }

    const auto before = snapshot_directory_names();
    std::filesystem::path spool;
    {
        auto snapshot_result = snapshot_source_file(source);
        REQUIRE(snapshot_result.ok());
        digamma::core::detail::SourceSnapshot snapshot =
            std::move(snapshot_result).value();
        spool = snapshot.path();
        std::atomic_bool cancel{true};
        const auto planned = plan_png_source_file(snapshot, 256 * 1024, &cancel);
        REQUIRE(!planned.ok());
        REQUIRE_EQ(planned.error(), CoreError::kInterrupted);
        REQUIRE(std::filesystem::exists(spool));
    }
    REQUIRE(!std::filesystem::exists(spool));
    require_no_new_snapshot_directories(before, snapshot_directory_names());
}

TEST(png_planned_range_cancellation_does_not_commit_partial_block_or_extent) {
    TempDir temp;
    const std::filesystem::path source = temp.path() / "source.png";
    const std::string source_bytes(kPlannedReadChunkSize * 2, 'x');
    {
        std::ofstream output(source, std::ios::binary);
        output.write(source_bytes.data(), static_cast<std::streamsize>(source_bytes.size()));
        REQUIRE(static_cast<bool>(output));
    }

    const auto before = snapshot_directory_names();
    std::filesystem::path spool;
    {
        auto snapshot_result = snapshot_source_file(source);
        REQUIRE(snapshot_result.ok());
        digamma::core::detail::SourceSnapshot snapshot =
            std::move(snapshot_result).value();
        spool = snapshot.path();
        std::ifstream input(spool, std::ios::binary);
        REQUIRE(static_cast<bool>(input));

        std::atomic_bool cancel{false};
        std::size_t chunks_read = 0;
        std::size_t bytes_read = 0;
        bool block_committed = false;
        std::vector<std::vector<std::byte>> blocks;
        std::vector<digamma::format::Extent> extents;
        const SourceRange range{0, 0, snapshot.size()};
        const auto read = read_and_commit_planned_range(
            input, range, &cancel,
            [&](std::span<const std::byte> bytes) {
                block_committed = true;
                blocks.emplace_back(bytes.begin(), bytes.end());
                extents.push_back({0, 0, bytes.size()});
                return digamma::core::Result<void>{};
            },
            [&](std::size_t chunk_size) {
                ++chunks_read;
                bytes_read += chunk_size;
                if (chunks_read == 1) {
                    cancel.store(true, std::memory_order_relaxed);
                }
            });

        REQUIRE(!read.ok());
        REQUIRE_EQ(read.error(), CoreError::kInterrupted);
        REQUIRE_EQ(chunks_read, std::size_t{1});
        REQUIRE_EQ(bytes_read, kPlannedReadChunkSize);
        REQUIRE(!block_committed);
        REQUIRE(blocks.empty());
        REQUIRE(extents.empty());
        REQUIRE(std::filesystem::exists(spool));
    }
    REQUIRE(!std::filesystem::exists(spool));
    require_no_new_snapshot_directories(before, snapshot_directory_names());
}

TEST(source_snapshot_enforces_a_bounded_size) {
    REQUIRE(kMaxSourceSnapshotSize >= 354'459'283ULL);

    TempDir temp;
    const std::filesystem::path source = temp.path() / "source.bin";
    {
        std::ofstream output(source, std::ios::binary);
        output << "12345";
        REQUIRE(static_cast<bool>(output));
    }

    const auto before = snapshot_directory_names();
    const auto result = snapshot_source_file(source, nullptr, 4);
    REQUIRE(!result.ok());
    REQUIRE_EQ(result.error(), CoreError::kTooLarge);
    require_no_new_snapshot_directories(before, snapshot_directory_names());
}

TEST(source_snapshot_rejects_symlinks_and_non_regular_files) {
    TempDir temp;
    const std::filesystem::path source = temp.path() / "source.bin";
    {
        std::ofstream output(source, std::ios::binary);
        output << "regular file";
        REQUIRE(static_cast<bool>(output));
    }

    const std::filesystem::path link = temp.path() / "source-link.bin";
    std::error_code error;
    std::filesystem::create_symlink(source, link, error);
    if (error) {
#ifndef _WIN32
        digamma::test::fail(__FILE__, __LINE__, "create_symlink", error.message());
#else
        if (error.value() == ERROR_PRIVILEGE_NOT_HELD) {
            std::printf("[ SKIP ] source_snapshot_rejects_symlinks_and_non_regular_files: "
                        "symlink creation requires privilege (Windows error %d: %s)\n",
                        error.value(), error.message().c_str());
        } else {
            digamma::test::fail(__FILE__, __LINE__, "create_symlink", error.message());
        }
#endif
    } else {
        const auto symlink_result = snapshot_source_file(link);
        REQUIRE(!symlink_result.ok());
        REQUIRE_EQ(symlink_result.error(), CoreError::kIoError);
    }

    const auto directory_result = snapshot_source_file(temp.path());
    REQUIRE(!directory_result.ok());
    REQUIRE_EQ(directory_result.error(), CoreError::kIoError);
}
