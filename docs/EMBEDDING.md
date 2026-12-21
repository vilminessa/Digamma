# Embedding Digamma

`Digamma::codec` is the embeddable product of this repository: the DGLZ and
DGLZ2 block codecs behind a small C++20 API. The archiver layers, the `dgm`
command-line tool and the `.v6` container are not part of it, so an application
can compress and decompress blocks without pulling in the archiver.

This document is the contract for embedding. The block formats themselves are
specified in [DGLZ.md](DGLZ.md) and [DGLZ2.md](DGLZ2.md); the API comments in
`include/digamma/codec/` are the reference for every declaration.

## Quick start

With an installed package:

```cmake
find_package(Digamma CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE Digamma::codec)
```

A version may be requested as well (`find_package(Digamma <version> CONFIG
REQUIRED)`): the package is compatible within the same minor version
(`SameMinorVersion`), so a request for the project's current minor version also
accepts later patch releases.

From a source checkout (or a vendored copy):

```cmake
add_subdirectory(third_party/Digamma)
target_link_libraries(my_app PRIVATE Digamma::codec)
```

When Digamma is added as a subdirectory, the archiver layers, the CLI, the
tests and the install rules are off by default: only the codec is built. The
target name `Digamma::codec` is the same in both modes (it is an alias of
`digamma_codec` in the source tree and the exported name of the installed
package).

```cpp
#include "digamma/codec/dglz.hpp"

using namespace digamma::codec;

const std::vector<std::byte> input = /* your block */;
const dglz::Result compressed = dglz::compress(input);
if (!compressed.ok()) {
    // compressed.status is a Status
}
const dglz::Result restored =
    dglz::decompress(compressed.bytes, static_cast<std::uint32_t>(input.size()));
```

## What to store next to a payload

The codec compresses one block into one payload; it does not store the
metadata needed to decode it. For every block keep:

| field | type | notes |
| --- | --- | --- |
| codec id | `std::uint8_t` | `0x00` STORE, `0x10` DGLZ, `0x11` DGLZ2 (`kCodecStore`, `kCodecDglz`, `kCodecDglz2` in `digamma/codec/dglz.hpp`) |
| uncompressed size | `std::uint32_t` | required by every decompress entry point |
| codec params | 24 bytes | `dglz::CodecParams` or `dglz2::CodecParams`, serialised with `encode_params` |

The 24-byte parameter block is **not** inside the payload. It belongs in your
container's codec table (in `.v6` that is the codec table inside the TOC chunk;
the standalone `CODX` chunk is not written in v1). DGLZ2's canonical decoder
takes a `CodecParams` argument and the codec registry marks DGLZ2 params as
required, so keep them for every DGLZ2 block. There is also a `Config` overload,
and the umbrella dispatcher decodes DGLZ2 with default parameters; those are
best-effort convenience paths for payloads written with the defaults, not a
substitute for the stored parameters. DGLZ v1 also carries parameters in the
container, but its decoder path can run from the payload header alone.

If you only use one codec and one configuration, you can store the params once
per archive instead of once per block.

## API overview

The umbrella header is `digamma/codec/dglz.hpp`. It includes:

- `digamma/codec/status.hpp` - `Status`, `Result`, `to_string`, `message`,
  `ok`, `failed` and the `std::error_code` bridge.
- `digamma/codec/dglz/dglz.hpp`, `dglz/params.hpp` - DGLZ v1.
- `digamma/codec/dglz2/dglz2.hpp`, `dglz2/params.hpp` - DGLZ2.
- A dispatcher by codec id: `compress`, `decompress`, `compress_into`,
  `decompress_into`, `find_codec`, `codec_name`, and
  `DIGAMMA_CODEC_API_VERSION` (currently 1).

The C++ namespace is `digamma::codec` (with `dglz`, `dglz2`, `rans` and `lz`
sub-namespaces). Each codec has two call shapes:

- `Result compress(std::span<const std::byte> data, const Config& config = {})`
  and `Result decompress(std::span<const std::byte> payload, std::uint32_t
  expected_size, ...)` return a `Result { Status status; std::vector<std::byte>
  bytes; }`. A default-built `Result` is a failure (`status = kInvalid`, empty
  bytes), so a success is always explicit.
- `Status compress_into(..., std::span<std::byte> out, std::size_t& written,
  ...)` and `Status decompress_into(..., std::span<std::byte> out, ...)` are the
  `noexcept` paths for callers that own the buffers. `decompress_into` uses
  `out.size()` as the expected size and reconstructs the block directly into
  `out`; `compress_into` compresses once and, when `out` is too small, reports
  the required size in `written` (the call is stateless, so a retry compresses
  again).

`Config` holds the tuning knobs (`max` preset, `lanes`, `segment_shift`,
`max_window`, `max_block_size`, and for DGLZ2 `rep`, `lit_ctx_bits`,
`adaptive`). `validate()` checks them; the entry points return `kInvalid` for
an invalid configuration.

`dglz2::params_of(config)` produces the parameter block that describes how to
decode blocks written with that configuration; `dglz::encode_params` /
`decode_params` and the `dglz2` equivalents serialise and validate it.

`digamma/version.hpp` is installed with the package and provides
`DIGAMMA_VERSION_STRING`, `DIGAMMA_VERSION_MAJOR/MINOR/PATCH` and
`digamma::kVersion`.

## Errors

Every entry point reports failures through `digamma::codec::Status`:

| status | meaning |
| --- | --- |
| `kOk` | success |
| `kInvalid` | inconsistent parameters, header, table or size field |
| `kTruncated` | a read ran past the end of the payload |
| `kCorrupt` | the payload decodes but does not reconstruct the block |
| `kUnsupported` | unknown codec id, version, flag or feature |
| `kOutOfMemory` | an allocation failed |

The remaining exceptions are allocation failures (and one argument error) in
APIs that cannot return a status:

- the legacy vector-returning `encode_params(const CodecParams&)` overloads
  can throw `std::bad_alloc`; the DGLZ one also throws `std::invalid_argument`
  when `reserved` is non-zero (prefer the noexcept overload that fills a
  `std::vector<std::byte>&`);
- `make_cpu_rans_backend()` can throw `std::bad_alloc` when its backend
  instance cannot be allocated;
- the lower-level rANS and LZ building blocks (`rans::encode`,
  `rans::write_frame`, `rans::read_frame`, `rans::build_lut`, `lz::encode`,
  `lz::decode_from_streams`) can throw `std::bad_alloc` from their internal
  buffers, even where they return a `Status`; the LZ encoder also rejects a bad
  configuration with `std::invalid_argument` (see `docs/LZ.md`);
- `message(status)` returns a `std::string`, so building the text can
  allocate as well.

The umbrella, DGLZ and DGLZ2 `Result`/`Status` entry points convert allocation
failures to `kOutOfMemory`. `to_string(status)` gives a stable machine-readable
name and `message(status)` a human-readable line. `Status` is also a
`std::error_code` enum through its ADL bridge.

## Memory, limits and untrusted input

Decompression always takes the expected uncompressed size; the codec never
guesses it from the payload. `Config::max_block_size` (default 1 GiB,
`kMaxBlockSize`) bounds one block: `expected_size` must be within it, and every
size field in the payload is validated against the remaining input before it
is used. A corrupt payload therefore cannot drive an allocation larger than a
small multiple of the block size.

For untrusted payloads:

- pass the exact `expected_size` from your own metadata, not from the payload;
- keep `max_block_size` as small as your use case allows;
- prefer `decompress_into` with a buffer of the expected size when you already
  own the memory;
- treat any non-`kOk` status as a hard failure and discard the block.

The codec payload carries no checksum of its own. If you need integrity
against accidental or malicious modification, keep the container's CRC32C (as
`.v6` does) or your own checksum next to the payload.

## Threads

All codec functions are reentrant and keep no mutable global state: different
blocks can be compressed or decompressed concurrently from different threads.
Configuration objects are copied per call. The one exception is
`dglz::RansBackend` (the optional acceleration seam, declared in
`digamma/codec/dglz/backend.hpp` - the umbrella header deliberately does not
include it): an instance keeps metrics and scratch buffers and is **not**
thread-safe, so give each thread its own or serialise access.

## Performance

- The `max` preset trades speed for ratio; the default is the fast preset.
- DGLZ2 with `adaptive = true` (the default) may disable REP and literal
  contexts per block when they do not pay off; the payload records what was
  used, so decoding needs no extra flag.
- `*_into` lets you own the output buffer: `decompress_into` reconstructs the
  block directly into it (the entropy stage still allocates its token streams
  and decoder tables), and `compress_into` returns the payload size in
  `written` (it compresses once; a retry with a larger buffer compresses
  again).
- `Config::rans_backend` lets the DGLZ decoder hand the entropy stage to
  another implementation for large blocks; it falls back to the CPU path.

## Compatibility

Two versioning axes are independent:

- **Package API**: `Digamma` follows semantic versioning; the version is the
  CMake `project()` version (`PROJECT_VERSION`, also exposed as
  `DIGAMMA_VERSION_STRING` / `digamma::kVersion` in `digamma/version.hpp`).
  `find_package` requests accept the same minor version and a compatible patch
  (`SameMinorVersion`). `DIGAMMA_CODEC_API_VERSION` (in the umbrella header)
  is bumped on incompatible API changes.
- **Payload formats**: DGLZ v1, DGLZ2 v2 and their parameter blocks have their
  own format versions. A future library release that keeps the API can still
  add or change a codec version; always check the params version and the
  payload header when mixing writers and readers. The format specifications in
  `docs/` are normative and stable per format version.

Code compiled against `Digamma::codec` from one release keeps working with
later patch releases of the same minor version. Do not assume that a payload
written by a newer build decodes with an older one: that depends on the payload
format version, not on the package version.

## Building for embedding

| option | top-level default | embedded default | meaning |
| --- | --- | --- | --- |
| `DIGAMMA_BUILD_ARCHIVER` | ON | OFF | archiver layers and `digamma_core` |
| `DIGAMMA_BUILD_CLI` | ON | OFF | the `dgm` executable (needs the archiver) |
| `DIGAMMA_BUILD_TESTS` | ON | OFF | the test suite |
| `DIGAMMA_INSTALL` | ON | OFF | install and CMake package export rules |
| `DIGAMMA_WITH_CUDA` | OFF | OFF | optional CUDA backend |
| `DIGAMMA_BUILD_FUZZ` | OFF | OFF | fuzz harnesses |
| `DIGAMMA_WARNINGS_AS_ERRORS` | OFF | OFF | treat warnings as errors |

The codec is always built, whatever the options. The defaults are computed
from `PROJECT_IS_TOP_LEVEL`, so `add_subdirectory` users get the embedded
defaults without setting anything; they can still enable any of them. The
helper modules carry a `Digamma` prefix (`DigammaOptions.cmake`,
`DigammaWarnings.cmake`, `DigammaCudaSupport.cmake`), so they cannot collide
with a host project's modules.

`Digamma::codec` is a static library only (`digamma_codec.lib` on MSVC). There
is no shared library yet. Digamma does not force a C runtime: with
`add_subdirectory` the codec is compiled by the consumer's toolchain and CRT
settings; an installed `.lib` was compiled by whoever built the package, so it
must match your final link. On MSVC that means the same `/MT` vs `/MD` choice
and the same configuration - Debug and Release standard libraries are not
interchangeable (different iterator debug levels) either. C++20 is required and
propagated as a public compile feature (`cxx_std_20`), so consumers do not need
to set `CMAKE_CXX_STANDARD` themselves.

## Limitations

- No streaming API: one block per call. Splitting input into blocks and
  reassembling them is the caller's job (the `.v6` container does this for the
  archiver).
- The codec stores no metadata: codec id, uncompressed size and params are
  yours to keep (see above).
- No encryption and no payload checksum.
- Windows/MSVC is the primary platform; GCC and Clang are supported by the
  code but the Linux build is best effort.

## Checking an integration

`tests/consumer/` contains two miniature projects built by CTest:

- `find_package`: installs the build tree into a temporary prefix and builds
  the shared `main.cpp` against `find_package(Digamma)`.
- `add_subdirectory`: embeds the source tree with the archiver, CLI, tests and
  install rules disabled.

Both compile the same program (DGLZ and DGLZ2 round trips, parameter
encode/decode, a truncated payload rejection and the version header) and run
it. They are the reference for a working integration; when changing the
package, run:

```powershell
ctest --test-dir build -R consumer --output-on-failure
```
