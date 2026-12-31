# Digamma

Digamma is a general-purpose archiver with its own block-based container format. The command-line tool is `dgm`
and archives use the `.v6` extension.

> Status: working MVP. `dgm a/x/e/l/t/i` operate on real `.v6` archives; `u`
> (update) and `d` (delete) are not implemented yet (exit code 2). The format
> and codec specifications are normative and live in [docs/](docs).

## What works

- **Commands**: `a` create or replace, `x` extract, `e` extract-flat, `l` list,
  `t` test integrity, `i` info, `h` help. `u` and `d` are parsed but not
  implemented.
- **Container**: the block-based `.v6` format (see [docs/FORMAT.md](docs/FORMAT.md)),
  with an authoritative footer, TOC/BLKX tail chunks, CRC32C integrity and a
  versioning policy (`format_version` family + `min_reader_version`).
- **Compression**: DGLZ, an LZ layer entropy-coded with interleaved rANS lanes
  (see [docs/DGLZ.md](docs/DGLZ.md)), plus the second-generation DGLZ2 codec
  (id `0x11`, see [docs/DGLZ2.md](docs/DGLZ2.md)); solid blocks, per-block codec
  ids, STORE fallback. `-mx=0..9` selects store/fast/max presets, and
  `--codec=<store|dglz|dglz2|media>` picks the block codec explicitly (the
  default is DGLZ2, `0x11`; `media` (`0x12`) is an explicit opt-in), and
  `--block-size=SIZE` / `--block-alignment=SIZE` tune the block layout.
- **Extraction**: safe path validation (no escapes from the output directory),
  overwrite modes (`ask`, `all`, `skip`, `rename`, `rename-new`, `none`),
  atomic file publication, include/exclude wildcards, mtime restoration. Hard
  links and symbolic links are not extracted: `x`/`e` report
  `kUnsupportedEntry`.
- **CLI**: UTF-8 arguments, JSON output documents (`--json`), progress modes
  (`auto`, `bar`, `plain`, `none`, `json`), cancellation with Ctrl+C, and
  `--max-decode-memory=SIZE` for a decode memory cap on untrusted archives.
  The full contract is [docs/CLI.md](docs/CLI.md).
- **Tests and benchmarks**: unit tests per module, round-trip and CLI
  integration tests wired into CTest, and a reproducible benchmark harness in
  [bench/](bench).

## Requirements

- CMake >= 3.28
- A C++20 compiler: MSVC (primary), GCC or Clang
- Optional: CUDA 12.x for the CUDA backend (`DIGAMMA_WITH_CUDA=ON`). The CUDA
  resource backend and the GPU rANS/DGLZ2 decode path are wired in and covered
  by tests; the CLI selects them according to `--device` (with `--cpu-fallback`
  controlling the CPU fallback). NVML and power limits are absent.

## Building

Windows + MSVC is the primary platform. Configure from a shell where
`vcvars64.bat` has been called (for example the "x64 Native Tools Command
Prompt for VS"):

```powershell
cmake --preset msvc-debug
cmake --build --preset msvc-debug
ctest --preset msvc-debug --output-on-failure
```

Presets: `msvc-debug`, `msvc-release` (Ninja + MSVC), `cpu-only` (Release,
CUDA off) and `cuda` (Release, CUDA on, architecture 86).

Without presets:

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

Useful CMake options: `DIGAMMA_BUILD_ARCHIVER` (default ON),
`DIGAMMA_BUILD_CLI` (default ON), `DIGAMMA_BUILD_TESTS` (default ON),
`DIGAMMA_INSTALL` (default ON), `DIGAMMA_BUILD_FUZZ` (default OFF),
`DIGAMMA_WITH_CUDA` (default OFF), `DIGAMMA_WARNINGS_AS_ERRORS`
(default OFF). When Digamma is embedded with `add_subdirectory`, the
archiver, CLI, tests and install default to OFF; see
[docs/EMBEDDING.md](docs/EMBEDDING.md).

CI (GitHub Actions) builds and tests on Windows/MSVC. A Linux job with
GCC + ASan/UBSan runs as **best effort** (`continue-on-error`) until the Linux
build is verified end to end; Windows is the supported platform today.

## Usage

```text
dgm <command> [<archive>] [<items>...] [<switches>...]

dgm a archive.v6 files...      create or replace archive from files or directories
dgm x archive.v6 [patterns...]  extract with full paths
dgm e archive.v6 [patterns...]  extract without paths
dgm l archive.v6 [patterns...]  list contents
dgm t archive.v6               test integrity
dgm i [archive.v6]             tool or archive information
dgm h                          help
```

Exit codes (`include/digamma/status.hpp`): 0 ok, 1 warning, 2 fatal, 3 usage,
4 password, 5 integrity, 130 interrupted. See [docs/CLI.md](docs/CLI.md) for
switches, JSON schemas and the exact behaviour.

## Layout

```text
include/digamma/   public headers (util, fs, format, codec, core, cuda, status)
src/util/          byte IO, varint, CRC32C, hex
src/fs/            UTF-8 paths, safe path checks, walk, file IO
src/format/        .v6 container: header, footer, chunks, TOC, BLKX
src/codec/lz/      LZ match finder, parser, token streams
src/codec/rans/    interleaved rANS entropy coder
src/codec/dglz/    LZ + rANS assembly (DGLZ v1)
src/codec/dglz2/   second-generation codec (DGLZ2, id 0x11)
src/codec/media/   media wrapper codec (id 0x12)
src/codec/stream/  streaming API and batch decoder (R6/R7)
src/core/          archive pipeline (create/list/extract/test/inspect),
                   codec registry, policies, progress, cancellation, resources
src/cli/           dgm executable, argument parser, output
src/cuda/          optional CUDA backend (rANS/LIT/LZ kernels, growing token arena, resources)
tests/             unit, round-trip, CLI integration
tests/fuzz/        decoder fuzz harnesses (DIGAMMA_BUILD_FUZZ)
bench/             benchmark harness and corpora
docs/              FORMAT, DGLZ, DGLZ2, MEDIA, RANS, LZ, CLI, ARCHITECTURE, EMBEDDING, DATA-TYPES, ADRs
```

Every `src/*` subdirectory owns its `CMakeLists.txt` and declares its targets
(OBJECT libraries aggregated into `digamma_codec`/`digamma_core` where
needed), so layers can be developed in parallel.

## Documentation

- [docs/FORMAT.md](docs/FORMAT.md) - `.v6` container specification
- [docs/DGLZ.md](docs/DGLZ.md) - DGLZ block codec specification
- [docs/DGLZ2.md](docs/DGLZ2.md) - DGLZ2 block codec specification
- [docs/MEDIA.md](docs/MEDIA.md) - media wrapper codec specification (id `0x12`)
- [docs/RANS.md](docs/RANS.md) - rANS entropy layer specification
- [docs/LZ.md](docs/LZ.md) - LZ token layer specification
- [docs/CLI.md](docs/CLI.md) - CLI grammar, options, exit codes, JSON documents
- [docs/EMBEDDING.md](docs/EMBEDDING.md) - embedding the codec as `Digamma::codec`
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) - layers, dependency rules, data flow
- [docs/DATA-TYPES.md](docs/DATA-TYPES.md) - what data compresses well, weak spots, optimization guidance
- [docs/PARALLEL-DEVELOPMENT.md](docs/PARALLEL-DEVELOPMENT.md) - ownership zones and merge rules for parallel branches
- [docs/ROADMAP.md](docs/ROADMAP.md) - ratio and speed tracks, milestones and their order
- [docs/adr/](docs/adr) - architecture decision records
- [bench/README.md](bench/README.md) - benchmark harness
- [CONTRIBUTING.md](CONTRIBUTING.md) - build/test/style workflow

## License

MIT, see [LICENSE](LICENSE). Third-party notices (currently none) are in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
