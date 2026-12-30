#include "writer_plan.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <limits>
#include <new>
#include <string>
#include <system_error>
#include <utility>

#include "archive_internal.hpp"
#include "png_segment.hpp"

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <winternl.h>
#include <sddl.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace digamma::core::detail {
namespace {

#ifdef _WIN32

class PrivateSecurityDescriptor {
public:
    ~PrivateSecurityDescriptor() {
        if (descriptor_ != nullptr) {
            LocalFree(descriptor_);
        }
    }

    PrivateSecurityDescriptor(const PrivateSecurityDescriptor&) = delete;
    PrivateSecurityDescriptor& operator=(const PrivateSecurityDescriptor&) = delete;
    PrivateSecurityDescriptor() = default;

    [[nodiscard]] bool initialize() {
        struct TokenGuard {
            HANDLE value;
            ~TokenGuard() {
                if (value != nullptr) {
                    CloseHandle(value);
                }
            }
        };

        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
            return false;
        }
        [[maybe_unused]] const TokenGuard token_guard{token};

        DWORD token_size = 0;
        const BOOL queried_size = GetTokenInformation(token, TokenUser, nullptr, 0, &token_size);
        if (queried_size || GetLastError() != ERROR_INSUFFICIENT_BUFFER || token_size == 0) {
            return false;
        }
        std::vector<std::byte> token_data(token_size);
        if (!GetTokenInformation(token, TokenUser, token_data.data(), token_size, &token_size)) {
            return false;
        }

        const auto* token_user = reinterpret_cast<const TOKEN_USER*>(token_data.data());
        LPWSTR user_sid = nullptr;
        if (!ConvertSidToStringSidW(token_user->User.Sid, &user_sid)) {
            return false;
        }

        struct LocalMemoryGuard {
            HLOCAL value;
            ~LocalMemoryGuard() {
                if (value != nullptr) {
                    LocalFree(value);
                }
            }
        };
        [[maybe_unused]] const LocalMemoryGuard user_sid_guard{user_sid};
        const std::wstring sddl = L"D:P(A;OICI;GA;;;" + std::wstring(user_sid) +
                                  L")(A;OICI;GA;;;SY)";
        return ConvertStringSecurityDescriptorToSecurityDescriptorW(
                   sddl.c_str(), SDDL_REVISION_1, &descriptor_, nullptr) != 0;
    }

    [[nodiscard]] PSECURITY_DESCRIPTOR get() const noexcept { return descriptor_; }

private:
    PSECURITY_DESCRIPTOR descriptor_ = nullptr;
};

using NtCreateFileFunction = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES,
                                               PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG, ULONG,
                                               ULONG, ULONG, PVOID, ULONG);

[[nodiscard]] NtCreateFileFunction nt_create_file() noexcept {
    const HMODULE module = GetModuleHandleW(L"ntdll.dll");
    if (module == nullptr) {
        return nullptr;
    }
    return reinterpret_cast<NtCreateFileFunction>(GetProcAddress(module, "NtCreateFile"));
}

[[nodiscard]] bool is_directory_handle(HANDLE handle) noexcept {
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    FILE_STANDARD_INFO standard{};
    return GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &attributes,
                                        sizeof(attributes)) &&
           GetFileInformationByHandleEx(handle, FileStandardInfo, &standard, sizeof(standard)) &&
           (attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
           (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 && standard.Directory;
}

[[nodiscard]] HANDLE open_trusted_temp_root(const std::filesystem::path& path) noexcept {
    HANDLE handle =
        CreateFileW(path.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return INVALID_HANDLE_VALUE;
    }
    if (!is_directory_handle(handle)) {
        CloseHandle(handle);
        return INVALID_HANDLE_VALUE;
    }
    return handle;
}

[[nodiscard]] HANDLE create_directory_relative(HANDLE root, const std::wstring& name,
                                               const PrivateSecurityDescriptor& security) noexcept {
    const NtCreateFileFunction create_file = nt_create_file();
    if (create_file == nullptr ||
        name.size() > std::numeric_limits<USHORT>::max() / sizeof(wchar_t)) {
        return INVALID_HANDLE_VALUE;
    }

    UNICODE_STRING object_name{};
    object_name.Buffer = const_cast<PWSTR>(name.c_str());
    object_name.Length = static_cast<USHORT>(name.size() * sizeof(wchar_t));
    object_name.MaximumLength = object_name.Length;

    OBJECT_ATTRIBUTES attributes{};
    attributes.Length = sizeof(attributes);
    attributes.RootDirectory = root;
    attributes.ObjectName = &object_name;
    attributes.Attributes = OBJ_CASE_INSENSITIVE;
    attributes.SecurityDescriptor = security.get();

    IO_STATUS_BLOCK io_status{};
    HANDLE directory = INVALID_HANDLE_VALUE;
    const NTSTATUS status =
        create_file(&directory, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | DELETE | SYNCHRONIZE,
                    &attributes, &io_status, nullptr, FILE_ATTRIBUTE_DIRECTORY,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_CREATE,
                    FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT |
                        FILE_OPEN_REPARSE_POINT,
                    nullptr, 0);
    return status >= 0 ? directory : INVALID_HANDLE_VALUE;
}

void delete_file_relative(HANDLE directory) noexcept {
    const NtCreateFileFunction create_file = nt_create_file();
    if (create_file == nullptr) {
        return;
    }

    static constexpr wchar_t kFileName[] = L"source.bin";
    UNICODE_STRING object_name{};
    object_name.Buffer = const_cast<PWSTR>(kFileName);
    object_name.Length = static_cast<USHORT>((std::size(kFileName) - 1) * sizeof(wchar_t));
    object_name.MaximumLength = object_name.Length;

    OBJECT_ATTRIBUTES attributes{};
    attributes.Length = sizeof(attributes);
    attributes.RootDirectory = directory;
    attributes.ObjectName = &object_name;
    attributes.Attributes = OBJ_CASE_INSENSITIVE;

    IO_STATUS_BLOCK io_status{};
    HANDLE file = INVALID_HANDLE_VALUE;
    const NTSTATUS status =
        create_file(&file, DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, &attributes, &io_status,
                    nullptr, FILE_ATTRIBUTE_NORMAL,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                    FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT |
                        FILE_OPEN_REPARSE_POINT,
                    nullptr, 0);
    if (status < 0) {
        return;
    }

    FILE_ATTRIBUTE_TAG_INFO file_attributes{};
    FILE_STANDARD_INFO file_standard{};
    if (GetFileInformationByHandleEx(file, FileAttributeTagInfo, &file_attributes,
                                     sizeof(file_attributes)) &&
        GetFileInformationByHandleEx(file, FileStandardInfo, &file_standard,
                                     sizeof(file_standard)) &&
        (file_attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
        !file_standard.Directory) {
        FILE_DISPOSITION_INFO disposition{TRUE};
        static_cast<void>(SetFileInformationByHandle(file, FileDispositionInfo, &disposition,
                                                     sizeof(disposition)));
    }
    CloseHandle(file);
}

class SourceInput {
public:
    ~SourceInput() {
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
    }

    SourceInput(const SourceInput&) = delete;
    SourceInput& operator=(const SourceInput&) = delete;
    SourceInput() = default;

    [[nodiscard]] bool open(const std::filesystem::path& path, std::uint64_t& size) noexcept {
        handle_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE || GetFileType(handle_) != FILE_TYPE_DISK) {
            close();
            return false;
        }

        FILE_ATTRIBUTE_TAG_INFO attributes{};
        FILE_STANDARD_INFO standard{};
        if (!GetFileInformationByHandleEx(handle_, FileAttributeTagInfo, &attributes,
                                          sizeof(attributes)) ||
            !GetFileInformationByHandleEx(handle_, FileStandardInfo, &standard,
                                          sizeof(standard)) ||
            (attributes.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) !=
                0 ||
            standard.Directory || standard.EndOfFile.QuadPart < 0) {
            close();
            return false;
        }
        size = static_cast<std::uint64_t>(standard.EndOfFile.QuadPart);
        return true;
    }

    [[nodiscard]] bool read(char* buffer, DWORD capacity, DWORD& received) noexcept {
        return ReadFile(handle_, buffer, capacity, &received, nullptr) != 0;
    }

private:
    void close() noexcept {
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(std::exchange(handle_, INVALID_HANDLE_VALUE));
        }
    }

    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

class SnapshotOutput {
public:
    ~SnapshotOutput() { static_cast<void>(close()); }

    SnapshotOutput(const SnapshotOutput&) = delete;
    SnapshotOutput& operator=(const SnapshotOutput&) = delete;
    SnapshotOutput() = default;

    [[nodiscard]] bool create(HANDLE directory, const PrivateSecurityDescriptor& security) noexcept {
        const NtCreateFileFunction create_file = nt_create_file();
        if (create_file == nullptr) {
            return false;
        }

        static constexpr wchar_t kFileName[] = L"source.bin";
        UNICODE_STRING object_name{};
        object_name.Buffer = const_cast<PWSTR>(kFileName);
        object_name.Length = static_cast<USHORT>((std::size(kFileName) - 1) * sizeof(wchar_t));
        object_name.MaximumLength = object_name.Length;

        OBJECT_ATTRIBUTES attributes{};
        attributes.Length = sizeof(attributes);
        attributes.RootDirectory = directory;
        attributes.ObjectName = &object_name;
        attributes.Attributes = OBJ_CASE_INSENSITIVE;
        attributes.SecurityDescriptor = security.get();

        IO_STATUS_BLOCK io_status{};
        const NTSTATUS status =
            create_file(&handle_, GENERIC_WRITE | SYNCHRONIZE, &attributes, &io_status,
                        nullptr, FILE_ATTRIBUTE_NORMAL,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_CREATE,
                        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT |
                            FILE_OPEN_REPARSE_POINT,
                        nullptr, 0);
        return status >= 0;
    }

    [[nodiscard]] bool write(const char* data, std::size_t size) noexcept {
        while (size != 0) {
            const DWORD chunk = static_cast<DWORD>(
                std::min<std::size_t>(size, static_cast<std::size_t>(MAXDWORD)));
            DWORD written = 0;
            if (!WriteFile(handle_, data, chunk, &written, nullptr) || written == 0) {
                return false;
            }
            data += written;
            size -= written;
        }
        return true;
    }

    [[nodiscard]] bool flush() noexcept { return true; }
    [[nodiscard]] bool close() noexcept {
        if (handle_ == INVALID_HANDLE_VALUE) {
            return true;
        }
        return CloseHandle(std::exchange(handle_, INVALID_HANDLE_VALUE)) != 0;
    }

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

#else

[[nodiscard]] bool is_directory_descriptor(int descriptor) noexcept {
    struct stat status {};
    return fstat(descriptor, &status) == 0 && S_ISDIR(status.st_mode);
}

class SourceInput {
public:
    ~SourceInput() {
        if (descriptor_ >= 0) {
            ::close(descriptor_);
        }
    }

    SourceInput(const SourceInput&) = delete;
    SourceInput& operator=(const SourceInput&) = delete;
    SourceInput() = default;

    [[nodiscard]] bool open(const std::filesystem::path& path, std::uint64_t& size) noexcept {
        descriptor_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (descriptor_ < 0) {
            return false;
        }
        struct stat status {};
        if (fstat(descriptor_, &status) != 0 || !S_ISREG(status.st_mode) || status.st_size < 0) {
            close();
            return false;
        }
        size = static_cast<std::uint64_t>(status.st_size);
        return true;
    }

    [[nodiscard]] ssize_t read(char* buffer, std::size_t capacity) noexcept {
        return ::read(descriptor_, buffer, capacity);
    }

private:
    void close() noexcept {
        if (descriptor_ >= 0) {
            ::close(std::exchange(descriptor_, -1));
        }
    }

    int descriptor_ = -1;
};

class SnapshotOutput {
public:
    ~SnapshotOutput() { static_cast<void>(close()); }

    SnapshotOutput(const SnapshotOutput&) = delete;
    SnapshotOutput& operator=(const SnapshotOutput&) = delete;
    SnapshotOutput() = default;

    [[nodiscard]] bool create(int directory) noexcept {
        descriptor_ = openat(directory, "source.bin",
                             O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                             S_IRUSR | S_IWUSR);
        if (descriptor_ < 0) {
            return false;
        }
        struct stat status {};
        if (fstat(descriptor_, &status) != 0 || !S_ISREG(status.st_mode) ||
            fchmod(descriptor_, S_IRUSR | S_IWUSR) != 0) {
            static_cast<void>(close());
            return false;
        }
        return true;
    }

    [[nodiscard]] bool write(const char* data, std::size_t size) noexcept {
        while (size != 0) {
            const ssize_t written = ::write(descriptor_, data, size);
            if (written < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return false;
            }
            if (written == 0) {
                return false;
            }
            data += written;
            size -= static_cast<std::size_t>(written);
        }
        return true;
    }

    [[nodiscard]] bool flush() noexcept { return true; }
    [[nodiscard]] bool close() noexcept {
        if (descriptor_ < 0) {
            return true;
        }
        const int descriptor = std::exchange(descriptor_, -1);
        return ::close(descriptor) == 0;
    }
    [[nodiscard]] int release() noexcept { return std::exchange(descriptor_, -1); }

private:
    int descriptor_ = -1;
};

#endif

}  // namespace

bool is_trusted_snapshot_root(std::uint64_t owner, std::uint64_t effective_owner,
                              bool writable_by_group_or_other, bool sticky) noexcept {
    return (owner == effective_owner && !writable_by_group_or_other) ||
           (sticky && (owner == 0 || owner == effective_owner));
}

Result<void> validate_file_block_plan(const FileBlockPlan& plan) try {
    std::vector<std::uint64_t> next_offsets(plan.file_sizes.size(), 0);

    for (const PlannedBlock& block : plan.blocks) {
        if (block.ranges.empty()) {
            return {CoreError::kInvalidArgument, "planned block has no source ranges"};
        }

        std::uint64_t block_size = 0;
        for (const SourceRange& range : block.ranges) {
            if (range.file_index >= plan.file_sizes.size()) {
                return {CoreError::kInvalidArgument, "planned range references an unknown file"};
            }
            if (range.length == 0) {
                return {CoreError::kInvalidArgument, "planned range is empty"};
            }
            if (block_size > kMaxPlannedBlockSize ||
                range.length > kMaxPlannedBlockSize - block_size) {
                return {CoreError::kTooLarge, "planned block exceeds 256 MiB"};
            }

            std::uint64_t& next = next_offsets[range.file_index];
            const std::uint64_t file_size = plan.file_sizes[range.file_index];
            if (range.offset != next || range.length > file_size - next) {
                return {CoreError::kInvalidArgument,
                        "planned ranges do not partition a source file in order"};
            }
            next += range.length;
            block_size += range.length;
        }
    }

    for (std::size_t index = 0; index < plan.file_sizes.size(); ++index) {
        if (next_offsets[index] != plan.file_sizes[index]) {
            return {CoreError::kInvalidArgument,
                    "planned ranges do not cover a source file exactly once"};
        }
    }
    return {};
} catch (const std::bad_alloc&) {
    return {CoreError::kOutOfMemory};
}

SourceSnapshot::~SourceSnapshot() {
    reset();
}

SourceSnapshot::SourceSnapshot(SourceSnapshot&& other) noexcept
    : directory_(std::exchange(other.directory_, std::filesystem::path{})),
      path_(std::exchange(other.path_, std::filesystem::path{})),
      size_(std::exchange(other.size_, 0))
#ifdef _WIN32
      ,
      directory_handle_(std::exchange(other.directory_handle_, -1))
#else
      ,
      root_descriptor_(std::exchange(other.root_descriptor_, -1)),
      directory_descriptor_(std::exchange(other.directory_descriptor_, -1)),
      file_descriptor_(std::exchange(other.file_descriptor_, -1)),
      directory_name_(std::exchange(other.directory_name_, std::string{}))
#endif
{}

SourceSnapshot& SourceSnapshot::operator=(SourceSnapshot&& other) noexcept {
    if (this != &other) {
        reset();
        directory_ = std::exchange(other.directory_, std::filesystem::path{});
        path_ = std::exchange(other.path_, std::filesystem::path{});
        size_ = std::exchange(other.size_, 0);
#ifdef _WIN32
        directory_handle_ = std::exchange(other.directory_handle_, -1);
#else
        root_descriptor_ = std::exchange(other.root_descriptor_, -1);
        directory_descriptor_ = std::exchange(other.directory_descriptor_, -1);
        file_descriptor_ = std::exchange(other.file_descriptor_, -1);
        directory_name_ = std::exchange(other.directory_name_, std::string{});
#endif
    }
    return *this;
}

void SourceSnapshot::reset() noexcept {
#ifdef _WIN32
    if (directory_handle_ != -1) {
        const HANDLE directory = reinterpret_cast<HANDLE>(std::exchange(directory_handle_, -1));
        delete_file_relative(directory);
        FILE_DISPOSITION_INFO disposition{TRUE};
        static_cast<void>(SetFileInformationByHandle(directory, FileDispositionInfo, &disposition,
                                                     sizeof(disposition)));
        CloseHandle(directory);
    }
#else
    if (directory_descriptor_ >= 0) {
        static_cast<void>(unlinkat(directory_descriptor_, "source.bin", 0));
        static_cast<void>(::close(std::exchange(directory_descriptor_, -1)));
    }
    if (root_descriptor_ >= 0) {
        if (!directory_name_.empty()) {
            static_cast<void>(
                unlinkat(root_descriptor_, directory_name_.c_str(), AT_REMOVEDIR));
        }
        static_cast<void>(::close(std::exchange(root_descriptor_, -1)));
    }
    if (file_descriptor_ >= 0) {
        static_cast<void>(::close(std::exchange(file_descriptor_, -1)));
    }
    directory_name_.clear();
#endif
    directory_.clear();
    path_.clear();
    size_ = 0;
}

Result<SourceSnapshot> snapshot_source_file(const std::filesystem::path& source,
                                            const std::atomic_bool* cancel,
                                            std::uint64_t max_size) try {
    SourceInput input;
    std::uint64_t source_size = 0;
    if (!input.open(source, source_size)) {
        return {CoreError::kIoError, "cannot open a regular source file without following links"};
    }
    if (source_size > max_size) {
        return {CoreError::kTooLarge, "source exceeds the snapshot size limit"};
    }

    std::error_code error;
    std::filesystem::path temp_root = std::filesystem::temp_directory_path(error);
    if (error) {
        return {CoreError::kIoError, "cannot locate the temporary directory"};
    }

#ifdef _WIN32
    PrivateSecurityDescriptor security;
    if (!security.initialize()) {
        return {CoreError::kIoError, "cannot secure a source snapshot"};
    }

    HANDLE root = open_trusted_temp_root(temp_root);
    if (root == INVALID_HANDLE_VALUE) {
        return {CoreError::kIoError, "cannot securely open the temporary directory"};
    }
    struct RootHandleGuard {
        HANDLE value;
        ~RootHandleGuard() {
            if (value != INVALID_HANDLE_VALUE) {
                CloseHandle(value);
            }
        }
    } root_guard{root};

    SourceSnapshot snapshot;
    HANDLE directory = INVALID_HANDLE_VALUE;
    std::wstring directory_name;
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
        const std::string suffix = "digamma-source-snapshot-" + unique_suffix();
        directory_name.assign(suffix.begin(), suffix.end());
        directory = create_directory_relative(root, directory_name, security);
        if (directory != INVALID_HANDLE_VALUE) {
            break;
        }
    }
    if (directory == INVALID_HANDLE_VALUE || !is_directory_handle(directory)) {
        if (directory != INVALID_HANDLE_VALUE) {
            FILE_DISPOSITION_INFO disposition{TRUE};
            static_cast<void>(SetFileInformationByHandle(directory, FileDispositionInfo,
                                                         &disposition, sizeof(disposition)));
            CloseHandle(directory);
        }
        return {CoreError::kIoError, "cannot create a private source snapshot directory"};
    }
    snapshot.directory_handle_ = reinterpret_cast<std::intptr_t>(directory);
    snapshot.directory_ = temp_root / directory_name;
    snapshot.path_ = snapshot.directory_ / L"source.bin";

    SnapshotOutput output;
    if (!output.create(directory, security)) {
        return {CoreError::kIoError, "cannot create source snapshot"};
    }
#else
    std::filesystem::path canonical_root = std::filesystem::canonical(temp_root, error);
    if (error) {
        return {CoreError::kIoError, "cannot resolve the temporary directory"};
    }
    const int root = ::open(canonical_root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    struct RootDescriptorGuard {
        int value;
        ~RootDescriptorGuard() {
            if (value >= 0) {
                ::close(value);
            }
        }
        [[nodiscard]] int release() noexcept { return std::exchange(value, -1); }
    } root_guard{root};
    if (root < 0 || !is_directory_descriptor(root)) {
        return {CoreError::kIoError, "cannot securely open the temporary directory"};
    }
    struct stat root_status {};
    if (fstat(root, &root_status) != 0 || !S_ISDIR(root_status.st_mode) ||
        !is_trusted_snapshot_root(
            static_cast<std::uint64_t>(root_status.st_uid),
            static_cast<std::uint64_t>(geteuid()),
            (root_status.st_mode & (S_IWGRP | S_IWOTH)) != 0,
            (root_status.st_mode & S_ISVTX) != 0)) {
        return {CoreError::kIoError, "temporary directory is not trusted for a source snapshot"};
    }

    SourceSnapshot snapshot;
    std::string directory_name;
    bool created = false;
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
        directory_name = "digamma-source-snapshot-" + unique_suffix();
        if (mkdirat(root, directory_name.c_str(), S_IRWXU) == 0) {
            snapshot.directory_name_.swap(directory_name);
            snapshot.root_descriptor_ = root_guard.release();
            created = true;
            break;
        }
        if (errno != EEXIST) {
            return {CoreError::kIoError, "cannot create a source snapshot directory"};
        }
    }
    if (!created) {
        return {CoreError::kIoError, "cannot allocate a unique source snapshot directory"};
    }

    const int directory =
        openat(snapshot.root_descriptor_, snapshot.directory_name_.c_str(),
               O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (directory < 0) {
        snapshot.reset();
        return {CoreError::kIoError, "cannot open the private source snapshot directory"};
    }
    snapshot.directory_descriptor_ = directory;
    struct stat directory_status {};
    if (fstat(directory, &directory_status) != 0 || !S_ISDIR(directory_status.st_mode) ||
        directory_status.st_uid != geteuid() ||
        fchmod(directory, S_IRWXU) != 0) {
        snapshot.reset();
        return {CoreError::kIoError, "cannot verify the private source snapshot directory"};
    }
    snapshot.directory_ = canonical_root / snapshot.directory_name_;
    snapshot.path_ = snapshot.directory_ / "source.bin";

    SnapshotOutput output;
    if (!output.create(directory)) {
        return {CoreError::kIoError, "cannot create source snapshot"};
    }
#endif

    std::array<char, 64 * 1024> buffer{};
    for (;;) {
        if (is_cancelled(cancel)) {
            return {CoreError::kInterrupted, "source snapshot cancelled"};
        }

#ifdef _WIN32
        DWORD received = 0;
        if (!input.read(buffer.data(), static_cast<DWORD>(buffer.size()), received)) {
            return {CoreError::kIoError, "cannot read source for snapshot"};
        }
        const std::size_t count_size = received;
#else
        ssize_t received = 0;
        do {
            received = input.read(buffer.data(), buffer.size());
        } while (received < 0 && errno == EINTR);
        if (received < 0) {
            return {CoreError::kIoError, "cannot read source for snapshot"};
        }
        const std::size_t count_size = static_cast<std::size_t>(received);
#endif
        if (count_size == 0) {
            break;
        }
        const std::uint64_t count = static_cast<std::uint64_t>(count_size);
        if (count > max_size - snapshot.size_) {
            return {CoreError::kTooLarge, "source exceeds the snapshot size limit"};
        }
        if (!output.write(buffer.data(), count_size)) {
            return {CoreError::kIoError, "cannot write source snapshot"};
        }
        snapshot.size_ += count;
    }

    if (!output.flush()) {
        return {CoreError::kIoError, "cannot flush source snapshot"};
    }
#ifdef _WIN32
    if (!output.close()) {
        return {CoreError::kIoError, "cannot close source snapshot"};
    }
#else
    snapshot.file_descriptor_ = output.release();
#endif
    if (is_cancelled(cancel)) {
        return {CoreError::kInterrupted, "source snapshot cancelled"};
    }
    return std::move(snapshot);
} catch (const std::bad_alloc&) {
    return {CoreError::kOutOfMemory};
} catch (const std::filesystem::filesystem_error&) {
    return {CoreError::kIoError, "source snapshot filesystem operation failed"};
}

Result<PngSourcePlan> plan_png_source_file(const SourceSnapshot& snapshot,
                                           std::uint64_t block_target,
                                           const std::atomic_bool* cancel) try {
    if (is_cancelled(cancel)) {
        return {CoreError::kInterrupted, "archive creation cancelled"};
    }
    if (block_target == 0) {
        return {CoreError::kInvalidArgument, "planned block target must be non-zero"};
    }
    block_target = std::min(block_target, kMaxPlannedBlockSize);
    codec::media::detail::PngPlan media_plan;
    const codec::Status planned = codec::media::detail::plan_png_file(
        snapshot.path(), snapshot.size(), media_plan, block_target, cancel);
    if (is_cancelled(cancel)) {
        return {CoreError::kInterrupted, "archive creation cancelled"};
    }
    if (planned == codec::Status::kOutOfMemory) {
        return {CoreError::kOutOfMemory};
    }
    if (planned != codec::Status::kOk) {
        return {CoreError::kIoError, "cannot scan the stable source snapshot"};
    }

    PngSourcePlan result;
    result.file_blocks.file_sizes.push_back(snapshot.size());
    result.media_png_transform = media_plan.transformable;
    if (media_plan.transformable) {
        result.file_blocks.blocks.reserve(media_plan.segments.size());
        for (codec::media::detail::PngSegment& segment : media_plan.segments) {
            if (is_cancelled(cancel)) {
                return {CoreError::kInterrupted, "archive creation cancelled"};
            }
            PlannedBlock block;
            block.ranges.push_back({0, segment.file_offset, segment.source_length});
            block.context = std::move(segment.context);
            block.alternate_context = std::move(segment.alternate_context);
            result.file_blocks.blocks.push_back(std::move(block));
        }
    } else {
        std::uint64_t offset = 0;
        while (offset < snapshot.size()) {
            if (is_cancelled(cancel)) {
                return {CoreError::kInterrupted, "archive creation cancelled"};
            }
            const std::uint64_t length =
                std::min(block_target, snapshot.size() - offset);
            PlannedBlock block;
            block.ranges.push_back({0, offset, length});
            result.file_blocks.blocks.push_back(std::move(block));
            offset += length;
        }
    }
    const Result<void> valid = validate_file_block_plan(result.file_blocks);
    if (!valid) {
        return {valid.status()};
    }
    return result;
} catch (const std::bad_alloc&) {
    return {CoreError::kOutOfMemory};
}

}  // namespace digamma::core::detail
