# Architecture

How the source tree is organised, which layer may use which, and where the
extension points are. The normative format and codec rules live in
[FORMAT.md](FORMAT.md), [DGLZ.md](DGLZ.md), [DGLZ2.md](DGLZ2.md) and
[CLI.md](CLI.md); the reasoning behind the big choices is recorded in
[adr/](adr/), and the planned work in [ROADMAP.md](ROADMAP.md). When several
branches work on the tree at once,
[PARALLEL-DEVELOPMENT.md](PARALLEL-DEVELOPMENT.md) defines which files each
branch owns and how changes are merged.

## Layers

```text
                      +----------------------+
                      |        cli           |  dgm executable, parser, output
                      +----------+-----------+
                                 | uses
                      +----------v-----------+
                      |        core          |  archive pipeline, policies,
                      |                      |  progress, cancel, resources
                      +--+-------+-------+---+
                         |       |       |
          +--------------+   +---v---+   +--------------+
          | format       |   | codec |   | fs           |
          | .v6 container|   | dglz  |   | filesystem   |
          +------+-------+   +--+----+   +--------------+
                 |              |
                 |        +-----+------+
                 |        |          |
                 |     +--v--+    +--v--+
                 |     | lz  |    |rans |
                 |     +-----+    +-----+
          +------v-------+
          |    util      |  byte IO, varint, CRC32C, hex
          +--------------+
```

| Layer | Directory | Responsibility |
|-------|-----------|----------------|
| util | `src/util`, `include/digamma/util` | Little-endian byte IO, LEB128 varint, CRC32C, hex helpers. No policy, no I/O. |
| fs | `src/fs`, `include/digamma/fs` | UTF-8 path conversion, safe relative-path classification, wildcard matching, directory walk, file IO. Most platform (`#ifdef _WIN32`) path code lives here; `core` also has small `_WIN32` branches (`path_stat.cpp`, `path_util.hpp`, `archive_writer.cpp`). |
| codec/lz | `src/codec/lz`, `include/digamma/codec/lz`, `include/digamma/codec/detail/lz` | LZ match finder, parser, encoder/decoder and the six token streams. `lz/common.hpp` is the public constants header; the machinery is in `detail/lz`. |
| codec/rans | `src/codec/rans`, `include/digamma/codec/rans`, `include/digamma/codec/detail/rans` | rANS entropy coder: frequency normalisation, reciprocal, interleaved lanes, frame serialisation. `rans/common.hpp` and `rans/codec.hpp` are public; the model and serialisation live in `detail/rans`. |
| codec/dglz | `src/codec/dglz`, `include/digamma/codec/dglz` | Assembles LZ + rANS into the DGLZ block payload (`docs/DGLZ.md`). Its `compress_with`/`decompress_with` is a local two-id switch (`0x00`, `0x10`) used by codec-level tests - not the container registry. |
| codec/dglz2 | `src/codec/dglz2`, `include/digamma/codec/dglz2` | Second-generation codec (`docs/DGLZ2.md`): REP distances, LIT contexts, adaptive feature selection, params v2/v3. |
| codec/media | `src/codec/media`, `include/digamma/codec/media` | MEDIA (`0x12`, `docs/MEDIA.md`): reader accepts payload v1/v2; writer emits v2 recipe 0 for ordinary blocks and may use schema-1 PNG recipe-1 blocks or the additive M2PN schema-2 RGB16 byte-plane layout through the context-aware compression seam. |
| codec/stream | `src/codec/stream`, `include/digamma/codec/stream.hpp`, `include/digamma/codec/detail/stream` | Streaming API over the block codecs (`CompressStream`, `DecompressStream`) and the batch decoder (`BatchDecoder`, `decode_batch`); the block-prefix scanner lives in `detail/stream`. |
| format | `src/format`, `include/digamma/format` | `.v6` structures: FileHeader, Footer, chunks, TOC, BLKX, block headers, serialisation, reader/writer primitives, format errors. `format::ByteSource` (span and file sources) is the random-access input shared with the core reader. |
| core | `src/core`, `include/digamma/core` | The archive pipeline: create, list, extract, test, inspect; the container codec registry (`codec_registry.cpp`); compression/overwrite policies; progress and cancellation; resource limits. |
| cli | `src/cli` | `dgm`: argument grammar, semantic validation, command dispatch, text/JSON output, error mapping, exit codes. |

## Dependency rules

The list above is a partial order; a layer may only use layers below it:

* `util` and `fs` depend on no other project layer (standard library only).
* `codec/lz` and `codec/rans` are self-contained; `codec/dglz` uses both.
  `codec/dglz2` shares `lz` constants and uses `rans`, but has its own match
  finder, parser and token streams.
* `codec/media` uses `codec/dglz2` (recipe 0 wraps a DGLZ2 stream); no other
  codec layer depends on media.
* `codec/stream` uses `codec/dglz` and `codec/dglz2` (their block entry points);
  it adds no format of its own, a stream is a concatenation of ordinary block
  payloads.
* `format` uses `util` (byte IO, varint, CRC32C). It does **not** know about
  `core` or `cli`.
* `core` uses `format`, `codec/dglz`, `codec/dglz2`, `fs` and `util`. It is
  the only layer that combines container and codec.
* `cli` uses `core`, `fs`, the public `status.hpp` and the generated
  `version.hpp`. It never reaches into `format` or `codec` internals.

Never include upward (`format` must not include `core`, `codec` must not include
`format`, ...). The codec layer deliberately knows nothing about the container:
the DGLZ payload is framed by `docs/DGLZ.md`, the block framing by
`docs/FORMAT.md`.

## Public headers

Public API lives under `include/digamma/`:

* `include/digamma/util/`, `fs/`, `format/`, `codec/...`, `core/` - one
  directory per layer, included as `#include "digamma/<layer>/<header>.hpp"`.
* `include/digamma/codec/detail/` - internal codec headers (LZ, rANS, DGLZ,
  DGLZ2 and stream internals). They are installed because public codec headers
  include them, but they are not API: anything under `detail/` may change
  without notice.
* `include/digamma/status.hpp` - process exit statuses shared by the CLI and
  the library.
* Generated headers `digamma/version.hpp` and `digamma/config.hpp` are written
  into the build tree (`<build>/generated/`) from the `.in` templates and are
  never committed.

Internal headers are not part of the public API. The archiver layers keep
theirs next to their sources in `src/`: `src/core/archive_internal.hpp`,
`path_util.hpp`, `path_stat.hpp`, `error_map.hpp`, `src/cli/args.hpp`,
`output.hpp`, `run.hpp`. The codec is the exception: its internal headers live
in `include/digamma/codec/detail/`, because public codec headers include them.

Every `src/*` subdirectory owns its `CMakeLists.txt` and declares its targets:
the layers declare OBJECT libraries (the CLI also builds the `dgm`
executable), and `src/codec` additionally wraps its objects in the static
`digamma_codec` (exported as `Digamma::codec`). `digamma_core` collects the
archiver objects and links `digamma_codec`, `digamma_format`, `digamma_fs` and
`digamma_util`, so the CLI and the tests link one target.

## Data flow: `dgm a` (add)

```text
argv (UTF-16 on Windows)
  -> cli/main.cpp          convert to UTF-8
  -> cli/run.cpp run_cli() parse (args.cpp) + validate capabilities
  -> core::create_archive  (archive_writer.cpp)
       fs::walk            enumerate items
       detail::stat_path    type, size, mtime, attributes
       fs::file_io         read file contents into the solid block buffer
       codec registry      compress each full block (default codec DGLZ2 0x11:
                           dglz2 parse -> rans encode)
       format::encode_block_header  frame the block (BLK header)
       format::BufferWriter         assemble the TOC / BLKX / META payloads
       format::Toc/BLKX             build the entry forest and the block index
       format::Footer               patch authoritative offsets and chunk sizes;
                                    FileHeader is rewritten last with count hints
  -> atomic rename of the temporary archive into place
```

Progress is pushed through the `core::ProgressEvent` sink; cancellation is an
`std::atomic_bool` polled between files, blocks and read chunks; on failure or
cancellation the temporary file is removed.

## Data flow: `dgm x` (extract)

```text
cli/run.cpp run_cli()
  -> core::extract_archive (archive_extract.cpp)
       detail::open_archive  format headers/footer/TOC/BLKX:
                              footer search, CRCs, META, TOC, BLKX;
                              every BLKX record is cross-checked with its BLK header
       per TOC entry
         fs::classify_relative_path  reject absolute, drive, '..', reserved names
         include/exclude wildcards   (fs::wildcard_match)
         detail::load_block          detail::decompress_codec (registry: DGLZ,
                                     DGLZ2) with the parameters from the TOC
                                     codec table, then the block checksum
         fs::write_all + fs::atomic_replace  temporary file + rename, mtime restored
```

The whole archive is never held in memory: blocks are decompressed on demand
with a one-block cache and verified as they are extracted.

## Extension points

1. **Codec registry.** `src/core/codec_registry.cpp` maps codec ids to
   decompress/validate/compress/encode-params hooks: `0x00` STORE, `0x10` DGLZ,
   `0x11` DGLZ2 (parameters required). The `codec::dglz::compress_with` /
   `decompress_with` pair in the codec layer is a separate two-id switch for
   codec-level tests, not the container registry. Id ranges are reserved in
   `docs/FORMAT.md` §11 (`0x20..0x2F` for GPU codecs). Codec parameters travel
   in the TOC codec table, so a new codec is added without touching the
   container layout.
2. **Resource backend.** `core::ResourceBackend` is the platform half of the
   resource-limit layer; `make_resource_backend()` returns the CUDA backend
   when `DIGAMMA_WITH_CUDA` builds it and the CPU backend otherwise. The CUDA
   backend enumerates devices, resolves a VRAM pool budget and accounts
   allocations; NVML power caps are not wired up yet (power fields are
   reported as 0). A resolved pool budget of 0 means "no VRAM available", never
   "unlimited" - a GPU scope that cannot reserve anything fails with
   `kOutOfMemory`, and the explicit "no limit" sentinel for the CUDA rANS
   backend is `cuda::kUnlimitedVramBytes` (`UINT64_MAX`).
   `core::ResourceScope` is the RAII handle, and `core::ResourceLimits` is
   shared by the CLI, the core and future GPU backends.
3. **CUDA branch.** `DIGAMMA_WITH_CUDA` adds `src/cuda` to the build and defines
   `DIGAMMA_HAS_CUDA` / `DIGAMMA_HAS_NVML` in the generated `digamma/config.hpp`
   (the CLI gets `DIGAMMA_CUDA_ENABLED`). `src/cuda` contains device/buffer
   helpers, rANS/LIT/LZ kernels, the resource backend, the growing and
   wave-scheduled token arena shared by `lz_parse_blocks`/`lz_decide_blocks`
   (`src/cuda/token_arena.hpp`) and the GPU adapters of the codec seams
   (`make_cuda_rans_backend`, `make_cuda_block_backend`). The
   backends are selected per `--device` in `src/core/accel.cpp`: when the
   resource snapshot resolves to a GPU, `make_rans_backend` /
   `make_dglz2_backend` return the CUDA adapters (a VRAM budget from
   `--gpu-max-memory`), otherwise the CPU backends; `--cpu-fallback` /
   `--no-cpu-fallback` control the fallback, and `src/core/archive_extract.cpp`
   passes the backends to the codec registry through `CodecContext`.
   NVML/power limits are still not implemented; the writer's compress path is
   not GPU-accelerated, and DGLZ2 (`0x11`) is the default write codec (DGLZ v1
   `0x10` remains available as an explicit choice). The CPU build is
   complete without CUDA.

## Platform notes

* Everything inside the program is UTF-8. On Windows the command line is read
  as UTF-16 and converted once in `main`, and paths are converted to the native
  encoding only at the filesystem boundary (`fs::utf8_to_wide` /
  `wide_to_utf8`).
* `#ifdef _WIN32` branches live in `fs` (paths, file attributes, directory
  walk), `cli` (argv, TTY, console code page) and a few `core` spots
  (`path_stat.cpp`, `path_util.hpp`, `archive_writer.cpp`).
* Windows + MSVC is the primary platform. Linux is built in CI on a best-effort
  basis (see the `continue-on-error` Linux job in `.github/workflows/ci.yml`).
* CUDA is optional and off by default.
