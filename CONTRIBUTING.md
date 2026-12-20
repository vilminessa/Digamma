# Contributing

Thanks for your interest in Digamma. This document covers the build, test and
review workflow.

## Prerequisites

- CMake >= 3.28 and a C++20 compiler. On Windows: MSVC from a shell where
  `vcvars64.bat` has been called (e.g. the "x64 Native Tools Command Prompt for
  VS"), plus Ninja.
- Optional: CUDA 12.x for `DIGAMMA_WITH_CUDA=ON`.
- Python 3.10+ only for the benchmark harness (`bench/`), which uses the
  standard library only.

## Build and test

Windows/MSVC (primary platform):

```powershell
cmake --preset msvc-debug
cmake --build --preset msvc-debug
ctest --preset msvc-debug --output-on-failure
```

Other presets: `msvc-release`, `cpu-only`, `cuda`. To pass extra options, add
them at configure time, e.g. `cmake --preset msvc-debug -DDIGAMMA_WARNINGS_AS_ERRORS=ON`.

Before opening a pull request, at least:

1. The build succeeds with warnings as errors where your platform supports it
   (`-DDIGAMMA_WARNINGS_AS_ERRORS=ON`).
2. `ctest --output-on-failure` is green.
3. New behaviour has a test.

Run a subset with `ctest --test-dir build/msvc-debug -R <regex>`.

### Build directories per agent/branch

Presets write to `build/<presetName>`, which is shared by everyone using the
same preset. When several agents or branches work in the same checkout, give
each one its own directory instead:

```powershell
cmake -S . -B build/agent-<name> -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build/agent-<name>
ctest --test-dir build/agent-<name> --output-on-failure
```

`build*/` is gitignored; never commit a build directory or generated headers
(`digamma/version.hpp`, `digamma/config.hpp` are produced in the build tree).
`CMakeUserPresets.json` is the supported place for personal presets and is
gitignored too.

## Code style

- C++20, formatted with the repository `.clang-format`
  (`clang-format -i <file>`); `.editorconfig` covers whitespace and line endings
  (LF, 4-space indent, 120 columns for C++, 2 for YAML/JSON).
- Follow the surrounding code: `[[nodiscard]]` on fallible returns, `Result`
  / status types instead of exceptions across API boundaries, no raw owning
  pointers, explicit little-endian serialisation.
- Public headers go to `include/digamma/<layer>/`; internal headers stay next
  to their sources in `src/`.
- Keep changes minimal and in scope. Do not reformat unrelated code.

## Architecture and ADRs

Architecture-level decisions (layering, format policy, codec choice,
dependency policy) are recorded as ADRs in `docs/adr/`. Read
[ADR 0001](docs/adr/0001-record-architecture-decisions.md) for the process:
one decision per file, immutable once accepted, superseded rather than edited.
Normative format and codec rules belong in `docs/FORMAT.md` and
`docs/DGLZ.md`, not in an ADR.

If your change alters documented behaviour, update the matching document
(`docs/FORMAT.md`, `docs/DGLZ.md`, `docs/CLI.md`, `docs/ARCHITECTURE.md`).

## Changelog

Every pull request updates the `[Unreleased]` section of
[CHANGELOG.md](CHANGELOG.md) under the right Keep a Changelog category
(Added, Changed, Fixed, Security, ...). Write user-visible entries, not a copy
of the commit titles.

## Pull requests

- One logical change per PR; include tests and documentation updates.
- Describe what changed and why; link the ADR when there is one.
- Do not commit generated files, benchmark results or local corpora
  (`bench/corpus/`, `bench/results/`, `bench/tmp/` are gitignored).
- No commit/push/deploy on behalf of the maintainers unless asked.

## License

By contributing you agree that your contributions are licensed under the MIT
license, see [LICENSE](LICENSE). Third-party code must be compatible with it
and recorded in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) - see
[ADR 0005](docs/adr/0005-mit-license-and-dependencies.md).
