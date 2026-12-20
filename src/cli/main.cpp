#include <cstddef>
#include <iostream>
#include <string>
#include <vector>

#include "digamma/fs/path.hpp"
#include "digamma/status.hpp"
#include "run.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#endif

// The rest of the program works with UTF-8 strings. On Windows argv from
// main() uses the ANSI code page, so the command line is fetched as UTF-16
// and converted; on other platforms argv is already the native encoding.
#ifdef _WIN32

int main() {
    int argc = 0;
    wchar_t** argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
    if (argv == nullptr) {
        std::cerr << "dgm: error: cannot read the command line\n";
        return digamma::to_int(digamma::ExitCode::kFatal);
    }

    std::vector<std::string> args;
    args.reserve(static_cast<std::size_t>(argc));
    for (int index = 0; index < argc; ++index) {
        args.push_back(digamma::fs::wide_to_utf8(argv[index]));
    }
    ::LocalFree(argv);

    ::SetConsoleOutputCP(CP_UTF8);
    return digamma::to_int(digamma::cli::run_cli(args, std::cout, std::cerr));
}

#else

int main(int argc, char** argv) {
    std::vector<std::string> args;
    args.reserve(static_cast<std::size_t>(argc));
    for (int index = 0; index < argc; ++index) {
        args.emplace_back(argv[index]);
    }
    return digamma::to_int(digamma::cli::run_cli(args, std::cout, std::cerr));
}

#endif
