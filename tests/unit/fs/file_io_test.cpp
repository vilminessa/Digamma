#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "digamma/fs/file_io.hpp"
#include "temp_dir.hpp"
#include "test.hpp"

using digamma::fs::IoError;
using digamma::fs::IoStatus;
using digamma::fs::FileHandle;
using digamma::fs::atomic_replace;
using digamma::fs::file_size;
using digamma::fs::read_all;
using digamma::fs::write_all;
using digamma::test::TempDir;

namespace {

std::vector<std::byte> to_bytes(std::string_view text) {
    std::vector<std::byte> data;
    data.reserve(text.size());
    for (const char value : text) {
        data.push_back(static_cast<std::byte>(value));
    }
    return data;
}

std::string to_text(const std::vector<std::byte>& data) {
    std::string text;
    text.reserve(data.size());
    for (const std::byte value : data) {
        text.push_back(static_cast<char>(value));
    }
    return text;
}

}  // namespace

TEST(write_read_roundtrip) {
    TempDir dir;
    const std::string path = dir.utf8() + "/roundtrip.bin";
    const std::vector<std::byte> data = to_bytes(std::string("A\0B\xFF", 4));

    const IoStatus written = write_all(path, data);
    REQUIRE(written.ok());

    const auto result = read_all(path);
    REQUIRE(result.status.ok());
    REQUIRE(result.data == data);
}

TEST(file_size_query) {
    TempDir dir;
    const std::string path = dir.utf8() + "/size.txt";
    REQUIRE(write_all(path, to_bytes("hello")).ok());

    std::uint64_t size = 0;
    REQUIRE(file_size(path, size).ok());
    REQUIRE_EQ(size, std::uint64_t{5});
}

TEST(read_missing_file) {
    TempDir dir;
    const auto result = read_all(dir.utf8() + "/missing.bin");
    REQUIRE(!result.status.ok());
    REQUIRE_EQ(result.status.code, IoError::kNotFound);
    REQUIRE(result.data.empty());
}

TEST(read_respects_limit) {
    TempDir dir;
    const std::string path = dir.utf8() + "/big.bin";
    REQUIRE(write_all(path, to_bytes("0123456789")).ok());

    const auto result = read_all(path, 4);
    REQUIRE(!result.status.ok());
    REQUIRE_EQ(result.status.code, IoError::kTooLarge);
    REQUIRE(result.data.empty());
}

TEST(file_handle_read_write) {
    TempDir dir;
    const std::string path = dir.utf8() + "/handle.txt";
    IoStatus status;
    {
        FileHandle handle = FileHandle::open_for_write(path, status);
        REQUIRE(status.ok());
        REQUIRE(handle.is_open());
        const std::string text = "handle";
        const auto data = std::as_bytes(std::span(text.data(), text.size()));
        REQUIRE_EQ(handle.write(data, status), text.size());
        REQUIRE(status.ok());
    }
    {
        FileHandle handle = FileHandle::open_for_read(path, status);
        REQUIRE(status.ok());
        std::byte buffer[16];
        const std::size_t received = handle.read(buffer, status);
        REQUIRE(status.ok());
        REQUIRE_EQ(received, std::size_t{6});
        REQUIRE_EQ(std::string(reinterpret_cast<const char*>(buffer), received), std::string("handle"));
    }
}

TEST(file_handle_missing) {
    TempDir dir;
    IoStatus status;
    const FileHandle handle = FileHandle::open_for_read(dir.utf8() + "/nope.txt", status);
    REQUIRE(!status.ok());
    REQUIRE_EQ(status.code, IoError::kNotFound);
    REQUIRE(!handle.is_open());
}

TEST(atomic_replace_over_existing) {
    TempDir dir;
    const std::string final_path = dir.utf8() + "/final.txt";
    const std::string tmp_path = dir.utf8() + "/final.tmp";
    REQUIRE(write_all(final_path, to_bytes("old")).ok());
    REQUIRE(write_all(tmp_path, to_bytes("new!")).ok());

    REQUIRE(atomic_replace(tmp_path, final_path).ok());

    const auto result = read_all(final_path);
    REQUIRE(result.status.ok());
    REQUIRE_EQ(to_text(result.data), std::string("new!"));

    std::uint64_t size = 0;
    REQUIRE_EQ(file_size(tmp_path, size).code, IoError::kNotFound);
}

TEST(atomic_replace_without_existing_target) {
    TempDir dir;
    const std::string final_path = dir.utf8() + "/fresh.txt";
    const std::string tmp_path = dir.utf8() + "/fresh.tmp";
    REQUIRE(write_all(tmp_path, to_bytes("fresh")).ok());

    REQUIRE(atomic_replace(tmp_path, final_path).ok());

    const auto result = read_all(final_path);
    REQUIRE(result.status.ok());
    REQUIRE_EQ(to_text(result.data), std::string("fresh"));
}
