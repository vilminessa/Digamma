#pragma once

namespace digamma {

// Process exit codes shared by the CLI and the library.
enum class ExitCode : int {
    kOk = 0,
    kWarning = 1,
    kFatal = 2,
    kUsage = 3,
    kPassword = 4,
    kIntegrity = 5,
    kInterrupted = 130,
};

constexpr int to_int(ExitCode code) noexcept {
    return static_cast<int>(code);
}

}  // namespace digamma
