#pragma once

#include <atomic>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <string_view>

namespace digamma::test {

// Creates a unique directory under the system temp directory and removes it
// (with everything inside) on destruction.
class TempDir {
public:
    TempDir() {
        static std::atomic<unsigned> counter{0};
        std::random_device random;
        const std::filesystem::path base = std::filesystem::temp_directory_path();
        for (;;) {
            const std::filesystem::path candidate =
                base / ("digamma_fs_test_" + std::to_string(random()) + '_' + std::to_string(counter.fetch_add(1)));
            std::error_code error;
            if (std::filesystem::create_directory(candidate, error)) {
                path_ = candidate;
                break;
            }
        }
    }

    ~TempDir() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    const std::filesystem::path& path() const {
        return path_;
    }

    // The directory as UTF-8 with '/' separators, the form the fs module uses.
    std::string utf8() const {
        const std::u8string text = path_.generic_u8string();
        return std::string(reinterpret_cast<const char*>(text.data()), text.size());
    }

private:
    std::filesystem::path path_;
};

inline void write_text_file(const std::filesystem::path& path, std::string_view content) {
    std::ofstream stream(path, std::ios::binary);
    stream.write(content.data(), static_cast<std::streamsize>(content.size()));
}

}  // namespace digamma::test
