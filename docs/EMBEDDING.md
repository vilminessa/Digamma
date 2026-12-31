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
| codec id | `std::uint8_t` | `0x00` STORE, `0x10` DGLZ, `0x11` DGLZ2, `0x12` MEDIA (`kCodecStore`, `kCodecDglz`, `kCodecDglz2`, `media::kCodecMedia`); MEDIA payload API remains in its own header and is registered by the archiver |
| uncompressed size | `std::uint32_t` | required by the block entry points, `push_block` and the batch decoder (the streaming `push` takes it from the payload prefix) |
| codec params | 24 bytes | `dglz::CodecParams`, `dglz2::CodecParams` or `media::Params` (the inner DGLZ2 parameter block), serialised with `encode_params` |

The 24-byte parameter block is **not** inside the payload. It belongs in your
container's codec table (in `.v6` that is the codec table inside the TOC chunk;
the standalone `CODX` chunk is not written in v1). The exact layout is
normative in [DGLZ.md](DGLZ.md) §3 and [DGLZ2.md](DGLZ2.md) §3, and mirrored by
`dglz/params.hpp` / `dglz2/params.hpp`. DGLZ2's canonical decoder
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
- `digamma/codec/stream.hpp` - the streaming API and the batch decoder:
  `CompressStream`, `DecompressStream`, `StreamLimits`, `StreamBlock`,
  `BatchBlock`, `BatchItemResult`, `BatchDecoder`, `decode_batch`,
  `kNoLimit`, `set_decode_memory_limit` and `decode_memory_limit` (see
  "Streaming and batch" below).

The media wrapper codec (`0x12`, `docs/MEDIA.md`) is registered by the `.v6`
archiver and can be selected explicitly with `--codec=media`; it is **not** part
of the standalone umbrella dispatcher. Include it explicitly with
`#include "digamma/codec/media/media.hpp"` (it provides `media::Params`,
`Config`, `compress`, `decompress`, `params_of` and `encode_params`/`decode_params`).

The C++ namespace is `digamma::codec` (with `dglz`, `dglz2`, `media`, `rans`
and `lz` sub-namespaces). Each codec has two call shapes:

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

The media wrapper has only the `Result` shape (`media::compress`,
`media::decompress`): it has no `*_into` entry points, because its payload is a
variable-length envelope assembled from the inner streams rather than one
in-place reconstruction.

`Config` holds the tuning knobs (`max` preset, `lanes`, `segment_shift`,
`max_window`, `max_block_size`, and for DGLZ2 `rep`, `lit_ctx_bits`,
`adaptive`, `parse_mode`, `optimal_window`, `sparse_tables`). `validate()`
checks them; the entry points return `kInvalid` for an invalid configuration.
The DGLZ2 defaults are `sparse_tables = true` (params v3, sparse tables allowed)
and `lit_ctx_bits = 3` (order-1 contexts 4..8 are opt-in).

`dglz2::params_of(config)` produces the parameter block that describes how to
decode blocks written with that configuration; `dglz::encode_params` /
`decode_params` and the `dglz2` equivalents serialise and validate it.

DGLZ2 parameter blocks exist in versions 2 and 3: both are 24 bytes and both
decode, v3 adds the `SPARSE_TABLES` flag and the order-1 context range. The
encoder writes version 3 by default; version 2 is written only when no v3
feature is requested (`sparse_tables = false` with `lit_ctx_bits <= 3`), and
then the tables are dense.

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
- the lower-level rANS and LZ building blocks do not catch their own
  exceptions: `rans::encode`, `rans::write_frame`, `rans::read_frame`,
  `rans::build_lut`, `lz::encode` and `lz::decode_from_streams` can throw
  `std::bad_alloc` from their internal buffers, even where they return a
  `Status`; `lz::decode_from_streams` also throws `LzException` on a malformed
  stream, and `lz::encode` throws `std::invalid_argument` for a bad
  configuration and `std::length_error` for a block that does not fit the
  32-bit size field (see `docs/LZ.md`);
- `message(status)` returns a `std::string`, so building the text can
  allocate as well.

The umbrella, DGLZ and DGLZ2 `Result`/`Status` entry points convert allocation
failures to `kOutOfMemory`. The stream and batch entry points
(`CompressStream`, `DecompressStream`, `BatchDecoder`, `decode_batch`) are
`noexcept` as well and report allocation failures as `kOutOfMemory`.
`to_string(status)` gives a stable machine-readable name and `message(status)`
a human-readable line. `Status` is also a `std::error_code` enum through its
ADL bridge.

## Memory, limits and untrusted input

The block entry points always take the expected uncompressed size; the codec
never guesses it from the payload. `Config::max_block_size` (default 1 GiB,
`kMaxBlockSize`) bounds one block there: `expected_size` must be within it,
and every size field in the payload is validated against the remaining input
before it is used. A corrupt payload therefore cannot drive an allocation
larger than a small multiple of the block size.

The streaming API has its own `StreamLimits` (see "Streaming and batch"):
`DecompressStream::push` takes each block's uncompressed size from the payload
prefix, because a DGLZ/DGLZ2 payload is self-delimiting, so
`StreamLimits::max_block_size` (default 16 MiB) - not `Config::max_block_size`
- is what bounds a block there. `max_total_in`, `max_total_out`,
`max_block_payload` and `expected_total_out` default to `kNoLimit`: set them
for untrusted streams. `max_decode_memory` also defaults to `kNoLimit`, but
there it means "fall back to the process-wide default" rather than "unlimited"
(see the table below).

For untrusted payloads:

- keep the applicable `max_block_size` as small as your use case allows (the
  `Config` one for single blocks, the `StreamLimits` one for streams);
- cap the estimated peak memory of one decoded block with
  `StreamLimits::max_decode_memory` (or `codec::set_decode_memory_limit()`
  for a process-wide default); `0` disables the check;
- pass the exact `expected_size` from your own metadata where the API takes
  it;
- prefer `decompress_into` with a buffer of the expected size when you already
  own the memory;
- treat a sticky non-`kOk` status as a hard failure and discard the block or
  stream. Misuse rejections are not sticky (see "Streaming and batch"): for
  example `DecompressStream::next` with a too small buffer returns `kInvalid`
  with `written` = required size, and a retry with a larger buffer succeeds.

The codec payload carries no checksum of its own. If you need integrity
against accidental or malicious modification, keep the container's CRC32C (as
`.v6` does) or your own checksum next to the payload.

## Streaming and batch

`digamma/codec/stream.hpp` (part of the umbrella) adds a streaming API for long
inputs and a batch decoder for many blocks. Both are `noexcept` and report
through `Status`.

### Streams

A stream is the concatenation of ordinary, independent block payloads of one
codec (DGLZ v1 or DGLZ2). Nothing is added between the blocks and the wire
format of a block does not change: every DGLZ/DGLZ2 payload is self-delimiting,
so the decoder finds the block boundaries itself. STORE has no self-delimiting
payload; a STORE block is fed explicitly with `push_block()`. Resource use is
bounded by one block, not by the stream length.

`CompressStream`:

- Constructors: `(block_size = 4 MiB, limits = {})`, `(const dglz::Config&,
  block_size, limits)` or `(const dglz2::Config&, block_size, limits)`; the
  first uses DGLZ v1.
- `push(data, consumed)` accepts input; a full block is encoded as soon as it
  is complete. Do not infer readiness from `consumed`: drain with `next()`
  after every push. `consumed` can equal `data.size()` while a block is
  already pending, and an empty push (with nothing pending) returns `kOk`
  with `consumed == 0` and no block.
- `flush()` encodes the current partial block; it is `kInvalid` while a block
  is still pending.
- `finish()` is `flush()` plus "no more input": later `push()`/`flush()` calls
  are rejected. `expected_total_out` is checked here.
- `next(StreamBlock&)` hands out the pending block (`payload`,
  `uncompressed_size`). The payload stays valid until the next call that
  produces a block or until the stream is destroyed.
- The output is deterministic: it depends only on the input bytes and the
  configuration, not on how the input was split into `push()` calls.

`DecompressStream`:

- Constructors: `(codec_id, params, limits)` with the 24-byte parameter block
  (it is parsed; STORE takes an empty span), or the typed
  `(const dglz::CodecParams&, limits)` /
  `(const dglz2::CodecParams&, limits)`.
- `push(data, consumed)` feeds stream bytes; block boundaries come from the
  payload prefix. Drain with `next()` (or check `pending_size()`) after every
  push instead of inferring readiness from `consumed`: a block can be pending
  even when `consumed == data.size()`, and an empty span (with nothing
  pending) returns `kOk` with `consumed == 0`. Not supported for STORE (use
  `push_block`).
- `push_block(payload, uncompressed_size)` feeds one already-delimited block.
  It is required for STORE and also accepted for DGLZ/DGLZ2; it is `kInvalid`
  while another block is pending.
- `pending_size()` is the uncompressed size of the pending block (0 when none
  is pending; an empty pending STORE block also reports 0 and is consumed by
  `next()` with an empty buffer).
- `next(out, written)` decodes the pending block. `out.size() <
  pending_size()` returns `kInvalid` with `written = pending_size()` and leaves
  the stream untouched, so retry with a larger buffer. Nothing pending
  returns `kOk` with `written = 0`; otherwise `kOk` with `written =
  pending_size()`. A decode error is fatal.
- `finish()` requires the stream to end on a block boundary (`kTruncated` for
  a partial trailing block), no pending block (`kInvalid`) and
  `expected_total_out` reached, if set.

Failures that latch are sticky: codec errors, limit violations and allocation
failures. Once one is returned, every later call returns it too. Misuse
rejections are not sticky and leave the state unchanged: `next()` with a too
small buffer (`kInvalid`, `written` = required size, retry with a larger
buffer), `push` on a STORE stream (`kUnsupported`), `push_block` while a block
is pending or while a partial inline block is buffered, `push`/`push_block`
after `finish()`, and the matching `CompressStream` rejections (`push`/`flush`
after `finish()`, `flush` while a block is pending).

### Limits

`StreamLimits` is shared by the streams and the batch decoder:

| field | default | meaning |
| --- | --- | --- |
| `max_block_size` | 16 MiB | largest uncompressed size of one block (`u32`, cannot be disabled: 0 rejects every non-empty block); also bounds `CompressStream`'s block size |
| `max_total_in` | `kNoLimit` | total bytes accepted by `push()`/`push_block()` |
| `max_total_out` | `kNoLimit` | total bytes produced (decoded or compressed) |
| `max_block_payload` | `kNoLimit` | largest encoded payload of one block |
| `max_decode_memory` | `kNoLimit` | estimated peak heap of decoding one block: token streams, entropy arena and output block (`2 * sum(raw_size) + expected_size` for DGLZ2); checked before those buffers are allocated; `kNoLimit` applies the process-wide default of `set_decode_memory_limit()`, `0` disables the check, any other value is the cap in bytes; only DGLZ2 can estimate its peak |
| `expected_total_out` | `kNoLimit` | if set, `finish()` requires exactly this many output bytes |

`kNoLimit` is `UINT64_MAX`. The 16 MiB default of `max_block_size` is
deliberately smaller than the 1 GiB block-level default: a stream is meant to
be safe on untrusted input.

`max_decode_memory` caps the estimated peak heap of decoding one block: the
token streams, the entropy arena and the output block. For DGLZ2 the estimate
is `2 * sum(raw_size) + expected_size` (with `sum(raw_size)` already bounded
by the 4N raw-symbol budget) and is checked after the directory is validated
but before those buffers are allocated; exceeding it returns `kInvalid`. Only
the DGLZ2 decoder can estimate its peak; other codecs ignore the field. When
`StreamLimits::max_decode_memory` is `kNoLimit`, the process-wide default from
`set_decode_memory_limit(bytes)` is used instead; `decode_memory_limit()`
returns it. The process-wide default starts at `0` (no check), is atomic and
thread-safe, and is applied by the direct DGLZ2 decode entry points as well;
an explicit `0` in `StreamLimits` disables the check even when the process-wide
default is non-zero. The `dgm` CLI maps `--max-decode-memory=SIZE` to this
process-wide default for the duration of one run (`docs/CLI.md` §4.5).

### Batch decoding

`decode_batch(blocks, outputs, results, limits = {})` decodes many blocks in
one call; `BatchDecoder` is the persistent form (its limits are fixed at
construction).

- `BatchBlock { codec_id; params; payload; expected_size; }`: `params` is the
  24-byte parameter block (empty means the codec defaults; for STORE it must be
  empty, `kInvalid` otherwise) and `expected_size` is exact, required for every
  codec, STORE included.
- `BatchItemResult { status; written; }`: on success `written` is the number
  of bytes written, when the output span was too small it is the required
  size.
- Mixed codecs and parameters are allowed. A failure of one block never stops
  the others: every entry of `results` is filled and the returned status is
  the first non-`kOk` item status (`kOk` if all succeeded).
- `results` needs one entry per block and `outputs[i]` must hold at least
  `blocks[i].expected_size` bytes; with fewer result slots than blocks the call
  returns `kInvalid`, and a block without a matching output span is reported as
  `kInvalid` for that item.
- `BatchDecoder` keeps no per-block heap state: the codec scratch of one
  `decompress_into()` call is the only allocation. Whether the allocator reuses
  it across blocks is an allocator behaviour, not a contract.

### Example

```cpp
#include "digamma/codec/dglz.hpp"

using namespace digamma::codec;

// Compress a long input into a stream of 4 MiB blocks.
CompressStream encoder(dglz::Config{}, 4u << 20);
std::vector<std::byte> wire;  // the stream: block payloads back to back
StreamBlock block;
for (std::span<const std::byte> rest = input; !rest.empty();) {
    std::size_t consumed = 0;
    if (encoder.push(rest, consumed) != Status::kOk) { /* fatal */ }
    rest = rest.subspan(consumed);
    while (encoder.next(block)) {
        wire.insert(wire.end(), block.payload.begin(), block.payload.end());
    }
}
if (encoder.finish() == Status::kOk) {
    while (encoder.next(block)) {
        wire.insert(wire.end(), block.payload.begin(), block.payload.end());
    }
}

// Decode it again.
DecompressStream decoder(dglz::CodecParams{});
std::vector<std::byte> out;
std::vector<std::byte> buffer(1u << 20);
for (std::span<const std::byte> rest = wire; !rest.empty();) {
    std::size_t consumed = 0;
    if (decoder.push(rest, consumed) != Status::kOk) { /* fatal */ }
    rest = rest.subspan(consumed);
    std::size_t written = 0;
    Status status = decoder.next(buffer, written);
    if (status == Status::kInvalid && written > buffer.size()) {
        buffer.resize(written);  // retry: the stream is intact
        status = decoder.next(buffer, written);
    }
    if (status != Status::kOk) { /* fatal */ }
    out.insert(out.end(), buffer.begin(), buffer.begin() + written);
}
if (decoder.finish() != Status::kOk) { /* truncated stream or limit hit */ }
// out == input when every status above was kOk.
```

## Threads

All codec functions are reentrant and keep no mutable global state: different
blocks can be compressed or decompressed concurrently from different threads.
Configuration objects are copied per call. The process-wide decode memory
default (`set_decode_memory_limit()` / `decode_memory_limit()`) is atomic and
thread-safe.

Backend objects of the acceleration seams - `dglz::RansBackend`
(`digamma/codec/dglz/backend.hpp`) and `dglz2::Backend`, `dglz2::ParseBackend`
and `dglz2::BlockBackend` (`digamma/codec/dglz2/backend.hpp`) - are also
thread-safe and may be shared by several threads: the CUDA backends serialise
calls on one instance with an internal mutex, and the CPU backends guard their
shared metrics and scratch (per-thread scratch for the DGLZ rANS decode, a short
mutex for the rest), so parallel extraction workers can share a single instance.
For the CUDA backends the serialization means calls on one instance run one at
a time, so the real parallelism of GPU decodes does not grow with the number of
threads sharing it. The DGLZ backend header is deliberately
not part of the umbrella (include it explicitly); the DGLZ2 backend types come
in through `dglz2/dglz2.hpp`.

A `CompressStream`, `DecompressStream` or `BatchDecoder` instance keeps its own
state: one instance drives one stream and must not be used concurrently from
several threads. Separate instances share no state, so different streams can
run in parallel.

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

Which data classes the codec handles well, where it is weak and what it does
not optimize yet is summarised in [DATA-TYPES.md](DATA-TYPES.md).

## Compatibility

Two versioning axes are independent:

- **Package API**: `Digamma` follows semantic versioning; the version is the
  CMake `project()` version (`PROJECT_VERSION`, also exposed as
  `DIGAMMA_VERSION_STRING` / `digamma::kVersion` in `digamma/version.hpp`).
  `find_package` requests accept the same minor version and a compatible patch
  (`SameMinorVersion`). `DIGAMMA_CODEC_API_VERSION` (in the umbrella header)
  is bumped on incompatible API changes.
- **Payload formats**: DGLZ v1, the DGLZ2 payload (header version 2) and its
  parameter blocks (versions 2 and 3) have their own format versions. A future
  library release that keeps the API can still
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
defaults without setting anything. They can still enable any option, with one
dependency: `DIGAMMA_BUILD_CLI` and `DIGAMMA_BUILD_TESTS` require
`DIGAMMA_BUILD_ARCHIVER` (configure fails otherwise). The helper modules carry
a `Digamma` prefix (`DigammaOptions.cmake`, `DigammaWarnings.cmake`,
`DigammaCudaSupport.cmake`), so they cannot collide with a host project's
modules.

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

- A stream is a concatenation of independent blocks: there is no cross-block
  dictionary or solid compression.
- The codec stores no metadata: codec id, uncompressed size and params are
  yours to keep (see above).
- No encryption and no payload checksum.
- Windows/MSVC is the primary platform; GCC and Clang are supported by the
  code but the Linux build is best effort.

## Checking an integration

`tests/consumer/` contains up to three miniature projects built by CTest
(`find_package` is registered only when `DIGAMMA_INSTALL=ON`, because it needs
an install tree):

- `find_package`: installs the build tree into a temporary prefix and builds
  the shared `main.cpp` against `find_package(Digamma)`.
- `add_subdirectory`: embeds the source tree with the archiver, CLI, tests and
  install rules disabled (the embedding defaults).
- `add_subdirectory_overrides`: embeds the source tree while the host project
  sets `DIGAMMA_BUILD_ARCHIVER=ON` and `DIGAMMA_INSTALL=ON` before
  `add_subdirectory()`, and verifies that the overrides win (CMP0077) and that
  the archiver target and package config really appear.

All three compile the same program (DGLZ and DGLZ2 round trips, parameter
encode/decode, a truncated payload rejection, a streaming round trip, a batch
decode and the version header) and run it. They are the reference for a
working integration; when changing the package, run:

```powershell
ctest --test-dir build -R consumer --output-on-failure
```
