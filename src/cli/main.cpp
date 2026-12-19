#include <iostream>

#include "args.hpp"
#include "digamma/status.hpp"
#include "digamma/version.hpp"
#include "output.hpp"

int main(int argc, char** argv) {
    using digamma::cli::CommandKind;
    using digamma::cli::ParseResult;
    using digamma::ExitCode;

    const ParseResult result = digamma::cli::parse(argc, argv);

    if (result.args.show_version) {
        std::cout << "dgm " << digamma::kVersion << " (" << digamma::kProjectName << ")\n";
        return digamma::to_int(ExitCode::kOk);
    }

    if (result.args.show_help) {
        digamma::cli::print_help(std::cout);
        return digamma::to_int(ExitCode::kOk);
    }

    if (argc <= 1) {
        digamma::cli::print_help(std::cerr);
        return digamma::to_int(ExitCode::kUsage);
    }

    if (!result.ok()) {
        digamma::cli::print_error(std::cerr, result.message);
        return digamma::to_int(ExitCode::kUsage);
    }

    if (result.args.command == CommandKind::kNone) {
        digamma::cli::print_error(std::cerr, "no command given");
        digamma::cli::print_help(std::cerr);
        return digamma::to_int(ExitCode::kUsage);
    }

    // Every command is still a stub.
    std::cerr << "dgm: " << result.args.command_name << ": not implemented yet\n";
    return digamma::to_int(ExitCode::kFatal);
}
