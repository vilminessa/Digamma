# Digamma

Digamma is an archiver in the spirit of 7-Zip. The command-line tool is `dgm`
and archives use the `.v6` extension.

> Status: early MVP. The repository is a scaffold: the CLI parses arguments,
> but no command is implemented and the `.v6` format is not specified yet.

## Requirements

- CMake >= 3.28
- A C++20 compiler: MSVC, GCC or Clang
- Optional: CUDA 12.9 (only for the CUDA backend, `DIGAMMA_WITH_CUDA=ON`)

## Building

On Windows, configure from a shell where `vcvars64.bat` has been called (for
example the "x64 Native Tools Command Prompt for VS"):

```powershell
cmake --preset msvc-debug
cmake --build --preset msvc-debug
```

Without presets:

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

Available presets: `msvc-debug`, `msvc-release` (Ninja + MSVC), `cpu-only`
(CUDA off) and `cuda` (CUDA on, architecture 86).

## Usage

```text
dgm --version                 print the version
dgm --help                    print help (also: dgm h)
dgm <command> [switches] <archive> [files...]
```

Commands: `a add`, `x extract`, `e extract-flat`, `l list`, `t test`,
`u update`, `d delete`, `i info`. All of them are stubs for now and exit
with code 2 ("not implemented yet").

Exit codes are defined in `include/digamma/status.hpp`: 0 ok, 1 warning,
2 fatal, 3 usage, 4 password, 5 integrity, 130 interrupted.

## Layout

```text
include/digamma/   public headers (status, generated version)
src/cli/           dgm executable and argument parser
src/core/          shared primitives
src/format/        .v6 archive container
src/codec/         LZ + rANS compression
src/fs/            filesystem access
src/util/          utilities
src/cuda/          optional CUDA backend
tests/             unit, round-trip, CLI and fuzz tests
docs/              format specification and design notes
bench/             benchmark harness and corpora
tools/             developer tooling
```

Every `src/*` subdirectory owns its `CMakeLists.txt` and declares an OBJECT
library, so layers can be developed in parallel.

## License

MIT, see [LICENSE](LICENSE).
