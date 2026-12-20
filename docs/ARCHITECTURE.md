# Architecture

How the source tree is organised, which layer may use which, and where the
extension points are. The normative format and codec rules live in
[FORMAT.md](FORMAT.md), [DGLZ.md](DGLZ.md) and [CLI.md](CLI.md); the reasoning
behind the big choices is recorded in [adr/](adr/).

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
| fs | `src/fs`, `include/digamma/fs` | UTF-8 path conversion, safe relative-path classification, wildcard matching, directory walk, file IO. The only layer with platform (`#ifdef _WIN32`) code for paths. |
| codec/lz | `src/codec/lz` | LZ match finder, parser, encoder/decoder and the six token streams. |
| codec/rans | `src/codec/rans` | rANS entropy coder: frequency normalisation, reciprocal, interleaved lanes, frame serialisation. |
| codec/dglz | `src/codec/dglz`, `include/digamma/codec/dglz` | Assembles LZ + rANS into the block payload of `docs/DGLZ.md`, plus the minimal codec registry dispatch. |
| format | `src/format`, `include/digamma/format` | `.v6` structures: FileHeader, Footer, chunks, TOC, BLKX, block headers, serialisation, reader/writer primitives, format errors. |
| core | `src/core`, `include/digamma/core` | The archive pipeline: create, list, extract, test, inspect; compression/overwrite policies; progress and cancellation; resource limits. |
| cli | `src/cli` | `dgm`: argument grammar, semantic validation, command dispatch, text/JSON output, error mapping, exit codes. |

## Dependency rules

The list above is a partial order; a layer may only use layers below it:

* `util` and `fs` depend on no other project layer (standard library only).
* `codec/lz` and `codec/rans` are self-contained; `codec/dglz` uses both.
* `format` uses `util` (byte IO, varint, CRC32C). It does **not** know about
  `core` or `cli`.
* `core` uses `format`, `codec/dglz`, `fs` and `util`. It is the only layer
  that combines container and codec.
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
* `include/digamma/status.hpp` - process exit statuses shared by the CLI and
  the library.
* Generated headers `digamma/version.hpp` and `digamma/config.hpp` are written
  into the build tree (`<build>/generated/`) from the `.in` templates and are
  never committed.

Internal headers stay next to their sources in `src/` and are not part of the
public API: `src/core/archive_internal.hpp`, `path_util.hpp`, `path_stat.hpp`,
`error_map.hpp`, `src/cli/args.hpp`, `output.hpp`, `run.hpp`.

Every `src/*` subdirectory owns its `CMakeLists.txt` and declares an OBJECT
library; the objects are aggregated into `digamma_core` (a static library) so
the CLI and the tests link one target.

## Data flow: `dgm a` (add)

```text
argv (UTF-16 on Windows)
  -> cli/main.cpp          convert to UTF-8
  -> cli/run.cpp run_cli() parse (args.cpp) + validate capabilities
  -> core::create_archive  (archive_writer.cpp)
       fs::walk            enumerate items
       detail::stat_path    type, size, mtime, attributes
       fs::file_io         read file contents into the solid block buffer
       codec::dglz         compress each full block (lz parse -> rans encode)
       format::BlockHeader frame the block, format::Writer write it
       format::Toc/BLKX    build the entry forest and the block index
       format::Footer      patch authoritative offsets and counts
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
         detail::load_block          codec::dglz::decompress with the parameters
                                     from the TOC codec table, then the block checksum
         fs::write_all + fs::atomic_replace  temporary file + rename, mtime restored
```

The whole archive is never held in memory: blocks are decompressed on demand
with a one-block cache and verified as they are extracted.

## Extension points

1. **Codec registry.** `codec::dglz::compress_with(codec_id, ...)` /
   `decompress_with(codec_id, ...)` dispatch by codec id; `0x00` is STORE and
   `0x10` is DGLZ. Id ranges are reserved in `docs/FORMAT.md` §11
   (`0x20..0x2F` for GPU codecs). Codec parameters travel in the TOC codec
   table, so a new codec is added without touching the container layout.
2. **Resource backend.** `core::ResourceBackend` is the platform half of the
   resource-limit layer; `make_resource_backend()` returns the CPU stub today
   and will select the CUDA/NVML backend when it lands. `core::ResourceScope`
   is the RAII handle, and `core::ResourceLimits` is shared by the CLI, the core
   and future GPU backends.
3. **CUDA branch.** `DIGAMMA_WITH_CUDA` adds `src/cuda` to the build and defines
   `DIGAMMA_HAS_CUDA` / `DIGAMMA_HAS_NVML` in the generated `digamma/config.hpp`
   (the CLI gets `DIGAMMA_CUDA_ENABLED`). The CPU build is complete without it;
   the GPU backend is not implemented yet (the CUDA directory is a
   placeholder).

## Platform notes

* Everything inside the program is UTF-8. On Windows the command line is read
  as UTF-16 and converted once in `main`, and paths are converted to the native
  encoding only at the filesystem boundary (`fs::utf8_to_wide` /
  `wide_to_utf8`).
* `#ifdef _WIN32` branches are confined to `fs` (paths, file attributes,
  directory walk) and `cli` (argv, TTY, console code page).
* Windows + MSVC is the primary platform. Linux is built in CI on a best-effort
  basis (see the `continue-on-error` Linux job in `.github/workflows/ci.yml`).
* CUDA is optional and off by default.
