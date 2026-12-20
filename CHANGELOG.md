# Changelog

All notable changes to this project are documented in this file.
The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/)
and the project uses [Semantic Versioning](https://semver.org/).

## [Unreleased]

Initial development. Nothing has been released yet; everything below is part
of the first unreleased version.

### Added

- **Build scaffold**: CMake >= 3.28 project for C++20 with MSVC, GCC and
  Clang, an optional CUDA backend (`DIGAMMA_WITH_CUDA`), a warning policy
  with `DIGAMMA_WARNINGS_AS_ERRORS`, Ninja presets (`msvc-debug`,
  `msvc-release`, `cpu-only`, `cuda`) and a header-only test harness wired
  into CTest.
- **util**: little-endian byte IO, LEB128 varint, CRC32C (Castagnoli), hex
  helpers.
- **fs**: UTF-8 paths with Win32 conversion at the boundary, relative-path
  classification for safe extraction, wildcard matching, recursive directory
  walk, file IO (`FileHandle`, `read_all`, `write_all`, `atomic_replace`).
- **format**: the `.v6` container - FileHeader, Footer, chunk framing, TOC
  entry forest, BLKX block index, block headers, META metadata, explicit
  field-by-field serialisation, reader/writer primitives and format errors.
- **codec**: LZ layer (match finder, parser, six token streams), interleaved
  rANS entropy coder (frequency normalisation, reciprocal, encoder/decoder,
  frame serialisation), the DGLZ assembly that glues both into one block
  payload, and the DGLZ2 second-generation codec (`0x11`, repeat distances,
  contextual literals). The codec registry lives in `core` and knows STORE
  `0x00`, DGLZ `0x10` and DGLZ2 `0x11`.
- **core**: the archive pipeline - `create_archive`, `list_archive`,
  `extract_archive`, `test_archive_report` / `test_archive`,
  `inspect_archive` - with compression presets, overwrite policies, progress
  events, cancellation and a neutral resource-limits layer with a pluggable
  backend. The CUDA resource backend is wired in when `DIGAMMA_WITH_CUDA=ON`;
  NVML and power limits are not implemented yet.
- **cuda**: optional CUDA backend - device, buffer and checksum helpers, the
  rANS encode/decode kernels covered by unit tests, and the resource backend.
  The kernels are not connected to CLI decoding yet.
- **cli**: the `dgm` executable with its own 7z-style argument parser,
  UTF-8 argv handling, semantic validation, error mapping and exit codes,
  text/table and JSON output, progress modes (`auto`, `bar`, `plain`, `none`,
  `json`), `--strict-checksums`, and the commands `a`, `x`, `e`, `l`, `t`,
  `i`, `h` (`u` and `d` are parsed but not implemented yet).
- **tests**: unit tests per module (util, fs, format, codec lz/rans/dglz/dglz2,
  core, cli, cuda), golden vectors, negative tests, round-trip and CLI
  integration tests. `tests/fuzz` ships decoder fuzz harnesses (libFuzzer, or a
  replay driver without it), enabled by `DIGAMMA_BUILD_FUZZ`.
- **bench**: a dependency-free Python benchmark harness with deterministic
  corpora, tool adapters (`dgm`, gzip, zstd, 7z), a verification gate
  (compress -> test -> decompress -> SHA-256), robust statistics (median,
  MAD, bootstrap CI, A/A noise, MDE), resume support and markdown reports.
- **docs**: `docs/FORMAT.md`, `docs/DGLZ.md`, `docs/DGLZ2.md`, `docs/RANS.md`,
  `docs/LZ.md`, `docs/CLI.md`, `docs/ARCHITECTURE.md`, the ADR log in
  `docs/adr/` (including ADR 0006, the DGLZ2 codec), this changelog,
  `CONTRIBUTING.md` and `THIRD_PARTY_NOTICES.md`.
- **CI**: GitHub Actions workflow - Windows/MSVC build + tests, and a
  best-effort Linux/GCC job with ASan/UBSan.

### Changed

- The CLI now reports and acts on the real feature set of `a/x/e/l/t/i`
  instead of the stub behaviour (see `docs/CLI.md`).
- Codec parameters are taken from the TOC codec table, not duplicated in the
  payload header (`docs/FORMAT.md` §8.3).

### Fixed

- Codec correctness, robustness and performance findings from review
  (bounds checks, state validation, allocation budgets).
- Forward-compatibility policy: version fields, required/optional flags,
  closed tail, and codec parameter authority are now enforced and tested.

### Security

- Every size field in a codec payload is validated against the remaining
  payload before use; decoding is bounded by the block size and an explicit
  output budget, so a corrupt block cannot drive a huge allocation.
- Extraction validates each archive path before writing (absolute paths,
  drive letters, UNC paths, `..`, reserved device names, trailing dots and
  spaces, invalid characters) and never writes outside the output directory;
  files are published atomically.
