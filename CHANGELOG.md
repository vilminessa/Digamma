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
- **media wrapper codec** (`0x12`, `docs/MEDIA.md`, ADR 0007): v1-compatible
  decoder and v2 recipe-0/PNG recipe-1 payload support registered in `.v6`.
  Explicit `--codec=media` adds MEDIA v2 recipe-0 blocks and plans supported
  static PNG stored-DEFLATE ranges from a bounded source snapshot. RGB16 static
  non-interlaced PNG ranges additionally try M2PN schema 2's high/low byte
  permutation; the writer compares all complete payload candidates and falls
  back to recipe 0 or STORE when not strictly smaller. Committed compressed
  recipe 0 or schema 1 requires reader revision 7, schema 2 requires 8, and
  STORE-only archives remain at 6.
- **codec streams**: `digamma/codec/stream.hpp` in the umbrella header -
  `CompressStream` and `DecompressStream` (`push`/`flush`/`finish`/`next`,
  block boundaries found from the payload prefix, `push_block` for STORE,
  retry when the output buffer is small, sticky fatal errors), `StreamLimits`
  (16 MiB default block limit plus optional total/payload caps) and the batch
  decoder (`BatchDecoder`/`decode_batch`) with per-block results.
- **codec ratio**: sparse frequency tables under parameter block version 3
  (`SPARSE_TABLES`) - a 32-byte presence bitmap plus the frequencies of the
  present symbols - enabled by default (up to 79% smaller payload on text).
  Order-1 literal contexts (`lit_ctx_bits` up to 8, compact cum+coarse model,
  escape to context 0) are available opt-in.
- **core**: the archive pipeline - `create_archive`, `list_archive`,
  `extract_archive`, `test_archive_report` / `test_archive`,
  `inspect_archive` - with compression presets, overwrite policies, progress
  events, cancellation and a neutral resource-limits layer with a pluggable
  backend. The CUDA resource backend is wired in when `DIGAMMA_WITH_CUDA=ON`;
  NVML and power limits are not implemented yet.
- **cuda**: optional CUDA backend - device, buffer and checksum helpers, the
  rANS encode/decode kernels (plain and contextual LIT) covered by
  differential tests against the CPU, the entropy and block backends, the GPU
  LZ parser (a parity oracle plus a two-stage decision kernel behind the
  `ParseBackend` seam) and the resource backend. The GPU decode path is wired
  into the archiver and CLI through `--device`, with the CPU as fallback.
- **cli**: the `dgm` executable with its own command-style argument parser,
  UTF-8 argv handling, semantic validation, error mapping and exit codes,
  text/table and JSON output, progress modes (`auto`, `bar`, `plain`, `none`,
  `json`), `--strict-checksums`, and the commands `a`, `x`, `e`, `l`, `t`,
  `i`, `h` (`u` and `d` are parsed but not implemented yet).
- **tests**: unit tests per module (util, fs, format,
  codec lz/rans/dglz/dglz2/media, core, cli, cuda), golden vectors, negative
  tests, round-trip and CLI
  integration tests. `tests/fuzz` ships decoder fuzz harnesses (libFuzzer, or a
  replay driver without it), enabled by `DIGAMMA_BUILD_FUZZ`. The `stream`
  fuzz target and the consumer checks cover the streaming and batch API.
- **bench**: a dependency-free Python benchmark harness with deterministic
  corpora, tool adapters (`dgm`, gzip, zstd), a verification gate
  (compress -> test -> decompress -> SHA-256), robust statistics (median,
  MAD, bootstrap CI, A/A noise, MDE), resume support and markdown reports.
  The acceptance protocol lives in `bench/PERF-PROTOCOL.md`.
- **docs**: `docs/FORMAT.md`, `docs/DGLZ.md`, `docs/DGLZ2.md`, `docs/MEDIA.md`,
  `docs/RANS.md`, `docs/LZ.md`, `docs/CLI.md`, `docs/ARCHITECTURE.md`,
  `docs/EMBEDDING.md`, `docs/DATA-TYPES.md`, `docs/PARALLEL-DEVELOPMENT.md`,
  `docs/ROADMAP.md`, the ADR log in `docs/adr/` (including ADR 0006, the DGLZ2 codec, and ADR 0007,
  the media wrapper codec), this changelog, `CONTRIBUTING.md` and
  `THIRD_PARTY_NOTICES.md`.
- **CI**: GitHub Actions workflow - Windows/MSVC build + tests, a best-effort
  Linux/GCC job with ASan/UBSan, and a best-effort CUDA compile gate.
- **codec API for embedding**: the public umbrella `digamma/codec/dglz.hpp`,
  a unified `codec::Status`/`codec::Result`, noexcept `compress_into` /
  `decompress_into` (the decode path reconstructs directly into the caller's
  buffer), and internal headers moved to `include/digamma/codec/detail/`.
- **CMake package**: `Digamma::codec` install/export with `DigammaConfig`
  (`SameMinorVersion`), `PROJECT_IS_TOP_LEVEL` defaults for
  `DIGAMMA_BUILD_ARCHIVER`, `DIGAMMA_BUILD_CLI`, `DIGAMMA_BUILD_TESTS` and
  `DIGAMMA_INSTALL`, consumer tests and `docs/EMBEDDING.md`.
- **rANS backend seam**: `dglz::RansBackend` with a CPU reference backend and
  an optional CUDA backend (`CudaRansBackend`). The DGLZ2 seam
  (`dglz2::Backend`, `dglz2::BlockBackend`) follows the same pattern with a
  CPU reference and a CUDA implementation.
- **GPU selection in the CLI**: `--device`, `--cpu-fallback` /
  `--no-cpu-fallback`, `--gpu-max-memory`, and resource reporting in `dgm i`.
- **codec selection in the CLI**: `dgm a --codec=<store|dglz|dglz2|media>` picks the
  block codec (default DGLZ2, `0x11`; `media` (`0x12`) is an explicit opt-in and
  does not change the default) and `AddOptions` carries the codec id to the
  writer. Unknown or unavailable codecs are usage errors; the TOC codec table
  gets real parameters from the selected encoder configuration.
- **block layout in the CLI**: `dgm a --block-alignment=SIZE` sets the
  alignment of block starts (`512`, `4096` (default) or `65536`; `K`/`M`
  suffix accepted, no suffix = bytes) and `--block-size=SIZE` sets the target
  size of one solid block (`256K`..`256M`, a multiple of 4096, default `4M`;
  `K`/`M`/`G` suffix, no suffix = bytes). `AddOptions::block_alignment` and
  `AddOptions::block_size` carry them to the writer; both values are recorded
  in the file header (`block_alignment`, `default_block_size`) and shown by
  `dgm i` (`docs/CLI.md` §4.6 and §4.7).
- **decode memory limit**: `dgm --max-decode-memory=SIZE` caps the estimated
  peak memory of decoding one block (token streams, entropy arena and output)
  so untrusted archives are refused before the buffers are allocated
  (`docs/CLI.md` §4.5). The codec API exposes the same cap as
  `StreamLimits::max_decode_memory` and as the process-wide
  `codec::set_decode_memory_limit()` / `codec::decode_memory_limit()`
  (`0` disables the check and is the default process-wide value;
  `StreamLimits::max_decode_memory == kNoLimit` falls back to the process-wide
  default). Only the DGLZ2 decoder can estimate its peak.
- **tests**: the DGLZ2 order-1 ratio report (`order1_ratio_report`) now has a
  three-level gate: by default it requires at least 3% micro gain and
  `micro8 - mde8 > 0` (plus a non-negative gain on every corpus),
  `DIGAMMA_ORDER1_GATE=1` additionally enforces the 1.5% MDE budget, and
  `DIGAMMA_ORDER1_JSON=<path>` writes the gain/MDE summary as JSON (schema 1,
  k=4/k=8 gains, MDE and per-corpus gains) for `bench/perf_gate.py`.
- **core**: `CoreError::kOutOfMemory` (machine name `out_of_memory`, exit
  code 2).
- **fs**: a saturating FILETIME/Unix-ns conversion helper
  (`include/digamma/fs/time.hpp`).
- **ByteSource**: one random-access source shared by the format and core
  readers. Canonical LEB128 moved into the codec layer, so `Digamma::codec`
  no longer depends on `util`.
- **tests**: a `DIGAMMA_SWEEP=1`-gated DGLZ2 parameter sweep report
  (`tests/unit/codec/dglz2/sweep_test.cpp`) over segment shift, lanes,
  adaptive and preset on six corpora; it prints `[sweep]` payload-size and
  decode-time lines and is skipped in a normal ctest run.
- **codec ratio**: reversible numeric pre-filter primitives
  (`include/digamma/codec/detail/dglz2/filters.hpp`,
  `src/codec/dglz2/filters.cpp`, `tests/unit/codec/dglz2/filters_test.cpp`):
  shuffle, delta, XOR and their fused shuffle variants, forward and inverse.

### Changed

- **DGLZ2 (`0x11`) is now the default write codec** for `dgm a` and
  `core::create_archive` (parameter block version 3, sparse tables).
  `--codec=dglz` (or `AddOptions::codec = 0x10`) still selects DGLZ v1,
  `--codec=media` (`0x12`) remains an explicit opt-in, and `--codec=store` /
  `-mx=0` still write STORE blocks.
- DGLZ2 compression defaults: `max` (and `ultra_match`) + `ParseMode::kAuto`
  selects the windowed optimal DP by default (`optimal_window = 65536`); `fast`
  stays on the greedy (length-based) walk. An explicit `ParseMode` is respected
  (`kGreedy` forces the greedy walk; `kOptimal` forces optimal DP). `lit_ctx_bits`
  defaults to 7 (order-1), so the default `Config` writes a v3 parameter block
  (`sparse_tables` is also enabled by default). The current decoder reads v2
  and v3; an older v2-only decoder will not read archives written with the
  default v3 parameters. A v2-safe payload/params layout remains available
  explicitly (`lit_ctx_bits <= 3` and `sparse_tables = false`). Measured effect (Release, one block):
  `prose_4m` 39987 -> 13631 B, `prose_1m` 7069 -> 3636 B, `prose_256k` 4030
  -> 2066 B; `json`/`mixed`/`random`/`rep` unchanged. Cost: higher encode
  time (decode unchanged).
- DGLZ2 parser parity (CPU and GPU): the cost-aware parser (lit_ctx-aware
  price model for `lit_ctx_bits` 0..8, Pareto front, windowed optimal DP) is
  mirrored by the CUDA decision kernel, including the optimal-DP kernel and the
  `parse_mode` / `optimal_window` plumbing. A chain match whose distance
  already sits in the REP state is coded as REP with the canonical (earliest)
  slot (MTF update as in the decoder); matches of 4 bytes at a new distance are
  rejected in the length-based, priced and optimal paths. The match finder
  gained a chainless h4/prev4 4-byte probe (`head4 = 2^(hash_bits-2)`) probed
  before the h5 chain in `find_best` and `find_pareto`, and the GPU stages the
  matching `prev4` array. The GPU parse oracle and decision kernel reproduce
  the CPU payload bit for bit; the backend only declines combinations it does
  not mirror (a cost-mode mismatch, an unknown parse mode, or an over-budget
  estimate), and optimal cost-aware parsing is supported. The `fast` preset
  keeps rep0-only search.
- The CLI now reports and acts on the real feature set of `a/x/e/l/t/i`
  instead of the stub behaviour (see `docs/CLI.md`).
- Codec parameters are taken from the TOC codec table, not duplicated in the
  payload header (`docs/FORMAT.md` §8.3), except the LZ framing fields (such
  as `segment_shift`) that stay in the payload header.
- `codec::Result{}` now defaults to a failure (`kInvalid`); success is always
  explicit.
- A zero VRAM budget means "no VRAM available", never "unlimited";
  `kUnlimitedVramBytes` is the explicit unlimited sentinel.
- DGLZ v1 parameters are strict: exactly 24 bytes, and the `reserved` field is
  decode-only. DGLZ2 selects its coding features adaptively per block.
- CMake modules renamed to `DigammaOptions.cmake`, `DigammaWarnings.cmake` and
  `DigammaCudaSupport.cmake`.
- DGLZ2 uses one segment per block by default (`Config::segment_shift = 0`,
  `lanes = 8`): about 27% smaller payload on text. `segment_shift = 16`
  remains available for frame-level parallelism.
- `-mmt` now scales compression and extraction: the writer and reader run
  blocks through a thread pool with an ordered commit, a byte-bounded queue
  and an LRU block cache.
- Codec parameter blocks are version 3 by default (sparse tables); version 2
  stays readable and is written when sparse tables are disabled.
- The benchmark no longer ships a third external archive-tool adapter.
- The GPU DGLZ2 parser now uses a growing, wave-scheduled token arena
  (`src/cuda/token_arena.hpp`) shared by `lz_parse_blocks` and
  `lz_decide_blocks`: each block starts at `size/4 + 16` tokens (clamped to
  `[min(1024, size + 2), size + 2]`), retries with a doubled capacity when
  the kernel reports a token overflow (up to the `size + 2` worst case), and
  blocks run in waves whose complete device staging (block data,
  hash/chain/prev arrays, token arenas, counters and descriptors) fits 64 MiB;
  a single block larger than the budget still runs alone. The VRAM budget
  check still covers the worst-case arena. Measured peak VRAM on a 4 MiB block
  dropped from ~113 to ~50 MiB (parse) and from ~122 to ~59 MiB (fast decide);
  on 16 MiB from ~436 to ~185 MiB and from ~487 to ~235 MiB.
- DGLZ2 CPU encoder optimisations: the match finder's hash table is sized from
  the block (`hash_bits_for_size`, 2^16..2^22 buckets), the fast/max presets
  carry the chain depth, nice length and lazy budget (8/128, 32/96, 1/2),
  feature selection estimates the payload size of every REP × LIT_CTX
  combination from token histograms and only overrides the heuristic with a
  0.3% margin, overlapped copies go through a faster `copy_match`, and
  per-stream `EncodeModel`s replace per-segment model rebuilds.
- Merged `dev-b` (media wrapper codec, DGLZ2 CPU optimisations, benchmark
  harness and corpora) into the CUDA-first branch; `src/codec/dglz2/dglz2.cpp`
  and `tests/fuzz/README.md` were the only conflicts.
- Repository hygiene: `.gitignore` covers editor, environment and Python
  artifacts, and the CI workflow declares `permissions: contents: read`. Re-adding the same Digamma tree is a no-op
  (guarded on `Digamma::codec`), `DIGAMMA_BUILD_FUZZ=ON` without tests warns,
  CUDA cache variables are only set in a top-level build, and
  `THIRD_PARTY_NOTICES.md` ships with the installed package.

### Fixed

- Parallel extraction deadlock: `ParallelBlockSource` pins the block the
  consumer is waiting for (`BlockCache::await`) so it is no longer evicted by
  prefetched insertions, keeping the wakeup condition alive. Worker startup
  and loader failures are also reported as errors instead of terminating the
  process.
- Codec correctness, robustness and performance findings from review
  (bounds checks, state validation, allocation budgets).
- Forward-compatibility policy: version fields, required/optional flags,
  closed tail, and codec parameter authority are now enforced and tested.
- `--json` output: invalid UTF-8 in archive names is replaced with U+FFFD,
  `no_command` no longer appends help text, and an unhandled exception still
  emits `dgm.error/1` plus the `finish` progress event.
- `dgm h` marks only `u` and `d` as not implemented.
- The device-aware round-trip test skips the GPU branch when no CUDA device is
  available instead of failing on driverless CI runners.
- STORE-path copies use `memmove` semantics, so overlapping input and output
  spans are safe.
- `bench/perf_gate.py aa` no longer fails when `--json` is omitted.
- The parse-backend token validator accepts 3-byte REP matches (`kMinMatch`)
  while keeping 4 bytes for a new distance.

### Security

- Every size field in a codec payload is validated against the remaining
  payload before use; decoding is bounded by the block size and an explicit
  output budget, so a corrupt block cannot drive a huge allocation.
- Extraction validates each archive path before writing (absolute paths,
  drive letters, UNC paths, `..`, reserved device names, trailing dots and
  spaces, invalid characters) and never writes outside the output directory;
  files are published atomically.
