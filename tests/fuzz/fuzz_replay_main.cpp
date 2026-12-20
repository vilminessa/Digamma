// Replay driver used where libFuzzer is unavailable (MSVC).
//
//   dgm_fuzz_replay <target> <file-or-directory>...
//
// Every input is passed through the same entry point libFuzzer would call, so a
// crash file found by a clang+libFuzzer run reproduces here. Directories are
// walked recursively, which makes "replay the seed corpus" a one-liner.

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <system_error>
#include <vector>

#include "fuzz_targets.hpp"

namespace {

namespace fs = std::filesystem;

bool read_file(const fs::path& path, std::vector<std::uint8_t>& out) {
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    if (!stream) {
        return false;
    }
    const std::streamoff end = stream.tellg();
    if (end < 0) {
        return false;
    }
    out.resize(static_cast<std::size_t>(end));
    stream.seekg(0, std::ios::beg);
    if (!out.empty() && !stream.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(end))) {
        return false;
    }
    return true;
}

int run_path(const fuzz::Target& target, const fs::path& path) {
    std::error_code error;
    if (fs::is_directory(path, error)) {
        fs::recursive_directory_iterator iterator(path, error);
        if (error) {
            std::fprintf(stderr, "cannot read directory %s: %s\n", path.string().c_str(), error.message().c_str());
            return 1;
        }
        int status = 0;
        for (const fs::directory_entry& entry : iterator) {
            if (entry.is_regular_file(error)) {
                status |= run_path(target, entry.path());
            }
        }
        return status;
    }

    std::vector<std::uint8_t> data;
    if (!read_file(path, data)) {
        std::fprintf(stderr, "cannot read %s\n", path.string().c_str());
        return 1;
    }
    target.entry(data.data(), data.size());
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <target> <file-or-directory>...\n", argv[0]);
        std::fprintf(stderr, "targets:");
        for (const fuzz::Target& target : fuzz::targets()) {
            std::fprintf(stderr, " %s", target.name);
        }
        std::fprintf(stderr, "\n");
        return 2;
    }

    const fuzz::Target* selected = nullptr;
    for (const fuzz::Target& target : fuzz::targets()) {
        if (std::string_view(target.name) == argv[1]) {
            selected = &target;
            break;
        }
    }
    if (selected == nullptr) {
        std::fprintf(stderr, "unknown target: %s\n", argv[1]);
        return 2;
    }

    int status = 0;
    for (int index = 2; index < argc; ++index) {
        status |= run_path(*selected, argv[index]);
    }
    return status;
}
