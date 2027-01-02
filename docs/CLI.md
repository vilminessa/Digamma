# `dgm` command-line interface

Status: **normative** for the CLI layer (`src/cli`). This document defines the
argument grammar, the option set, exit codes, the stdout/stderr contract and
the machine-readable JSON documents. The archive format itself is specified in
[FORMAT.md](FORMAT.md).

---

## 1. Conventions

* All strings inside the program are **UTF-8**. On Windows the command line is
  read as UTF-16 and converted to UTF-8 before parsing, so non-ASCII paths and
  patterns survive unchanged. Paths use `/` as the separator.
* **stdout carries data, stderr carries diagnostics.** Listings, info output,
  extracted JSON responses and tables go to stdout; errors, warnings, progress,
  prompts and status lines go to stderr.
* The exit code (§8) is the primary machine-readable result; text messages are
  for humans and may change.

---

## 2. Grammar

```
dgm <command> [<archive>] [<items>...] [<switches>...]
```

* Switches may appear **anywhere**, including before the command. The first
  non-switch token is the command.
* After the command the first operand is the archive path. The meaning of the
  remaining operands depends on the command: input paths for `add`, include
  patterns for `extract`/`extract-flat`/`list`.
* `i` (info) does not need an archive; `h` is the help command.
* `--` ends switch parsing. The first positional token after it can still
  select the command when none was chosen yet; once a command is known every
  token is an operand, even one that starts with `-`.
* When the archive operand has no extension and the file does not exist,
  `.v6` is appended (`dgm a out file.txt` → `out.v6`). `--no-auto-ext`
  disables this.
* `@listfile` is expanded **only in operand positions** (never as an option
  value) and only before `--`: every non-empty line becomes an operand, never
  an option or a command. `@@name` is the literal operand `@name`. A list file
  that cannot be opened is a usage error (exit 3). Lines are UTF-8; CRLF and a
  UTF-8 BOM are tolerated.

---

## 3. Commands

Canonical long names are used in JSON documents and progress events.

| Short | Long           | Needs archive | v1 status | Purpose |
|-------|----------------|---------------|-----------|---------|
| `a`   | `add`          | yes           | implemented | add files to the archive |
| `x`   | `extract`      | yes           | implemented | extract files with full paths |
| `e`   | `extract-flat` | yes           | implemented | extract files without paths |
| `l`   | `list`         | yes           | implemented | list archive contents |
| `t`   | `test`         | yes           | implemented | test archive integrity |
| `u`   | `update`       | yes           | not implemented (exit 2) | update files in the archive |
| `d`   | `delete`       | yes           | not implemented (exit 2) | delete files from the archive |
| `i`   | `info`         | no            | implemented | show tool or archive information |
| `h`   | `help`         | no            | implemented | show help |

`h`/`help` is a command only in command position: `dgm a archive.v6 help`
treats `help` as an item name.

`dgm i <archive>` prints the TOC codec table with hexadecimal codec ids and
the parameter size, for example `codec dglz2 (id 0x11, params 24 B)`.

---

## 4. Options

Value forms are exact: a token matches an option name first, then one of the
separators listed below. Long names may be written with **one or two dashes**
(`-overwrite=skip` is `--overwrite=skip`; it is never read as `-o verwrite`).

| Option | Accepted forms | Notes |
|--------|----------------|-------|
| `-h`, `--help` | `-h`, `--help`, `-help` | show help |
| `--version` | `--version`, `-version` | show version |
| `-o DIR` | `-o DIR`, `-oDIR`, `-o=DIR` | output directory for `x`/`e` (default `.`) |
| `-mx=N` | `-mx=N`, `-mxN` | compression level 0..9 (§4.2) |
| `-x PAT` | `-x PAT`, `-x!PAT`, `-x=PAT`, `--exclude PAT`, `--exclude=PAT` | exclude pattern, repeatable |
| `-i PAT` | `-i PAT`, `-i!PAT`, `-i=PAT`, `--include PAT`, `--include=PAT` | include pattern, repeatable |
| `-mmt` | `-mmt`, `-mmt=N`, `--threads=N` | worker thread count for `a`, `x` and `e`; `-mmt 4` is **not** accepted |
| `-y`, `--yes` | `-y`, `--yes`, `-yes` | same as `--overwrite=all` |
| `--overwrite=MODE` | `--overwrite=MODE`, `-overwrite=MODE` | `all`, `skip`, `rename`, `rename-new`, `none`, `ask` |
| `-q`, `--quiet` | `-q`, `--quiet`, `-quiet` | repeatable counter |
| `-v`, `--verbose` | `-v`, `--verbose`, `-verbose` | repeatable counter |
| `--json` | `--json`, `-json` | machine-readable output |
| `--progress=MODE` | `--progress=MODE`, `-progress=MODE` | `auto`, `bar`, `plain`, `none`, `json` |
| `-bd` | `-bd` | same as `--progress=none` |
| `--no-auto-ext` | `--no-auto-ext`, `-no-auto-ext` | do not append `.v6` |
| `--strict-checksums` | `--strict-checksums`, `-strict-checksums` | `x`, `e`, `t`: fail on checksums this build cannot verify |
| `--max-decode-memory=SIZE` | `--max-decode-memory=SIZE`, `-max-decode-memory=SIZE` | cap the estimated peak memory of decoding a block; K/M/G binary suffix, no suffix = MiB (§4.5) |
| `--device=SPEC` | `--device=SPEC`, `-device=SPEC` | `auto`, `cpu`, `gpu`, `gpu:N` or `N` (§4.3) |
| `--codec=NAME` | `--codec=NAME`, `-codec=NAME` | `a`: block codec `store`, `dglz`, `dglz2` or explicit opt-in `media` (default `dglz2`) (§4.4) |
| `--block-alignment=SIZE` | `--block-alignment=SIZE`, `-block-alignment=SIZE` | `a`: alignment of block starts, `512`, `4096` (default) or `65536` bytes; K/M suffix accepted (§4.6) |
| `--block-size=SIZE` | `--block-size=SIZE`, `-block-size=SIZE` | `a`: target size of one solid block, `256K`..`256M` bytes and a multiple of 4096 (default `4M` = 4 MiB); K/M/G suffix accepted, no suffix = bytes (§4.7) |
| `--no-cpu-fallback` | `--no-cpu-fallback`, `-no-cpu-fallback` | forbid falling back to the CPU |
| `--cpu-fallback` | `--cpu-fallback`, `-cpu-fallback` | allow the CPU fallback (default) |
| `--gpu-max-memory=SIZE` | `--gpu-max-memory=SIZE`, `-gpu-max-memory=SIZE` | GPU memory limit; K/M/G binary suffix, no suffix = MiB (§4.3) |
| `--` | `--` | end of switches |

Repetition rules:

* Scalar options (`-o`, `-mx`, `--overwrite`, `--progress`, `--threads`,
  `--device`, `--gpu-max-memory`, `--max-decode-memory`, `--block-alignment`,
  `--block-size`, `--codec`, `-p`) keep the **last** value.
* `--cpu-fallback` and `--no-cpu-fallback` also follow the last-one-wins rule,
  including relative to `--device` forms that clear the fallback (§4.3).
* `-q`/`-v` are counters. Both may be given; the effective verbosity is
  `verbose - quiet`. Informational messages are suppressed when
  `quiet > verbose`.
* `-x` and `-i` accumulate in order. Excludes win over includes.

`--strict-checksums` is accepted by `x`, `e` and `t`. Without it, a block
whose checksum algorithm is not implemented in this build is still decoded
(so codec errors are caught) but not checksummed: the command succeeds with a
warning and exit code 0. With it, such a block is an error
(`kUnsupportedEntry`, exit 2).

### 4.1 Switches rejected in v1

These parse successfully but `validate()` rejects them with an explicit error
and exit code 3 instead of silently ignoring them:

| Switch | Message |
|--------|---------|
| `-p`, `--password` | `password support not implemented yet` |
| `-so` | `option '-so' is not supported yet` |
| `-si` | `option '-si' is not supported yet` |
| `--dry-run` | `option '--dry-run' is not supported yet` |

`--dry-run` is deliberately not implemented in v1: a plan would still need the
full input walk and TOC read, and the commands do the real work atomically
anyway. It will be added together with confirmation prompts.

`-mmt[=N]` and `--threads=N` set the worker thread count for `a`, `x` and `e`
(parallel block compression on add, parallel block decoding on extract). A bare
`-mmt` is accepted everywhere (commands that do not use threads ignore it); an
explicit value (`-mmt=N`, `--threads=N`) is rejected for commands that do not
support it with `option '-mmt=N' is not supported by command '<name>'`. The
value must be >= 1; `-mmt` without a number uses the hardware thread count.

### 4.2 Compression levels

`-mx=N` selects the core compression preset for `add`:

| `-mx` | Core preset | Meaning |
|-------|-------------|---------|
| absent | `kAuto` | try the fast preset, keep it only when it shrinks the block |
| `0` | `kStore` | store blocks uncompressed |
| `1`..`5` | `kFast` | try the fast preset, fall back to store |
| `6`..`9` | `kMax` | try the max preset, fall back to store |

### 4.3 Device and memory selection

`--device=SPEC` fills `core::ResourceLimits`:

| Spec | `device` | `allow_cpu_fallback` |
|------|----------|----------------------|
| `auto` | nullopt (auto) | unchanged |
| `cpu` | `-1` (force CPU) | unchanged |
| `gpu` | nullopt (auto GPU) | `false` |
| `gpu:N` or `N` | `N` | `false` |

The GPU forms clear the CPU fallback when they are parsed; a later
`--cpu-fallback` turns it back on, and a later `--no-cpu-fallback` turns it off.
`--device` values are case-sensitive. Negative indexes (`--device=-1`,
`--device=gpu:-1`), an empty `gpu:` and anything that is not a non-negative
decimal number are usage errors (exit 3).

`--gpu-max-memory=SIZE` sets `vram_bytes`. `SIZE` is a decimal number with an
optional binary suffix: `K` = KiB, `M` = MiB, `G` = GiB (case-insensitive). No
suffix means MiB, so `--gpu-max-memory=512` is 512 MiB. A `%` suffix is rejected
(percentage limits are not supported), and zero, an empty value or trailing
garbage is a usage error (exit 3).

Requested resources are validated and shown by `dgm i` (text and
`dgm.info/1` JSON), and are passed to the core operation options
(`AddOptions`, `ExtractOptions`, `TestOptions`) for the resource layer to
resolve.

### 4.4 Codec selection

`--codec=NAME` selects the block codec for `add`:

| `NAME` | Id | Meaning |
|--------|----|---------|
| absent | `0x11` | DGLZ2 (default; parameter block version 3) |
| `store` | `0x00` | store blocks uncompressed |
| `dglz` | `0x10` | DGLZ v1 |
| `dglz2` | `0x11` | DGLZ2 |
| `media` | `0x12` | MEDIA wrapper (explicit opt-in) |

Without `--codec` the writer uses DGLZ2 (`0x11`) with parameter block version 3
(sparse tables). `--codec=dglz` selects DGLZ v1 (`0x10`) explicitly.

`--codec=store` (like `-mx=0`) never compresses: every block is STORE and the
TOC codec table stays empty, because STORE is implicit. With any other codec a
block that does not get strictly smaller is still stored. DGLZ2 requires a TOC
codec table entry, so an archive with DGLZ2 blocks carries its parameter block
(visible in `dgm i`). `--codec=media` explicitly opts into the MEDIA wrapper
(it is never selected by default); omitting `--codec` keeps the DGLZ2 default.
The archive's `min_reader_version` follows the codecs actually committed:
compressed MEDIA schema1/recipe0 blocks require reader 7, a committed MEDIA
schema2 block (the RGB16 per-row high/low shuffle) raises it to 8, and an
archive with no compressed MEDIA blocks (including the DGLZ2 default and a
`--codec=media -mx=0` STORE-only run) keeps reader 6. The option is accepted
by `a` only; another command rejects it with
`option '--codec' is not supported by command '<name>'`.

An unknown name, or a codec that is not registered in this build, is a usage
error (exit 3):
`unknown codec 'lzma' (expected store, dglz, dglz2 or media)` or
`codec 'dglz2' is not available in this build`.

The compression level wins over the codec: with `-mx=0` (or `--codec=store`)
blocks are stored uncompressed whatever codec was named, and no warning is
emitted. `--codec=dglz2 -mx=0` therefore writes a STORE archive with no DGLZ2
blocks and no codec table entry.

### 4.5 Decode memory limit

`--max-decode-memory=SIZE` caps the **estimated peak memory of decoding one
block**: the token streams, the entropy arena and the output block together.

It exists for **untrusted archives**. The DGLZ2 decoder's documented budget is
up to 4N raw symbols for an N-byte block plus the N-byte output (§12 of
[DGLZ2.md](DGLZ2.md)), so a payload of a few kilobytes with one-symbol tables
can make the decoder allocate roughly 9N bytes before it notices that the
payload is bogus. With the option set, that estimate is checked against the
directory *before* the buffers are allocated and the block fails with a codec
error (exit 2) instead.

`SIZE` uses the same binary suffixes as `--gpu-max-memory`: `K` = KiB,
`M` = MiB, `G` = GiB (case-insensitive), no suffix means MiB. Zero, an empty
value or trailing garbage is a usage error (exit 3). The option is accepted
anywhere and affects every command that decodes (`x`, `e`, `t`); the cap
applies to DGLZ2 blocks (the only codec that can estimate its peak). Without
the option, or with a value above the estimate, decoding is unchanged: every
archive that decoded before still decodes.

The CLI applies the value as the process-wide codec default
(`codec::set_decode_memory_limit()`) for the duration of the run; the
equivalent embedding API is `StreamLimits::max_decode_memory`
(`docs/EMBEDDING.md`).

### 4.6 Block alignment

`--block-alignment=SIZE` sets the alignment of block starts in the archive
written by `add` (`AddOptions::block_alignment`). `SIZE` is a byte count with
an optional binary suffix (`K` = KiB, `M` = MiB, case-insensitive); only the
alignments the format allows are valid: `512`, `4096` (the default) or
`65536`. An empty value, any other number or trailing garbage is a usage error
(exit 3).

The alignment trades padding against I/O friendliness: every block starts on an
alignment boundary, so the 4096 default wastes a few kilobytes of padding in a
tiny archive, while `512` keeps it small. `4096` (or `65536`) is the better
choice when large archives are mmap'ed or read with direct I/O, where the buffer
alignment should match the device block size. The value is recorded in the file
header (shown by `dgm i`), and readers accept all three, so a 512-aligned
archive is read like any other.

### 4.7 Block size

`--block-size=SIZE` sets the target size of one solid block written by `add`
(`AddOptions::block_size`). `SIZE` is a byte count with an optional binary
suffix (`K` = KiB, `M` = MiB, `G` = GiB, case-insensitive); no suffix means
bytes, so `--block-size=262144` equals `--block-size=256K`. The value must be
a multiple of 4096 in `[256K, 256M]` (the `.v6` `default_block_size`
limits). The default is `4M` (4 MiB). An empty value, zero, a value outside
the range, a value not divisible by 4096, trailing garbage or a missing value
is a usage error (exit 3).

A larger block gives better compression on large inputs (more of the data is
presented to the codec as one solid stream) at the cost of memory: one block
is buffered and compressed at a time (times `--threads` with parallel
compression). A smaller block limits peak memory and lets multithreaded `add`
split the work into more parallel blocks. The value is recorded in the file
header as `default_block_size` (shown by `dgm i`), and readers accept any
valid block size, so archives written with a custom size are read like any
other.

---

## 5. Overwrite modes

`x`/`e` decide what happens when the destination already exists:

| Mode | Meaning |
|------|---------|
| `ask` | ask once before extracting (default; interactive) |
| `all` | replace everything (`-y`/`--yes`) |
| `skip` | keep existing files, print a warning listing them |
| `rename` | write the new file under a free name `name (1).ext` |
| `rename-new` | rename the existing file, then write the new one |
| `none` | never replace; an existing destination is an error (exit 2) |

The `ask` prompt is shown on stderr when stdin is a terminal:

```
overwrite existing files? [y]es/[n]o/[a]ll/[s]kip/[r]ename:
```

`y`/`a` map to `all`, `n`/`s` to `skip`, `r` to `rename`. Without a terminal
`ask` is a usage error (exit 3) telling the user to pass `-y` or
`--overwrite=<mode>`; it never waits for input that cannot arrive.

---

## 6. Progress

`--progress=MODE`:

| Mode | Behaviour |
|------|-----------|
| `auto` | `bar` when stderr is a terminal, `none` otherwise (default) |
| `bar` | a progress bar on stderr; downgraded to `none` when stderr is not a terminal |
| `plain` | one human-readable line per progress event on stderr (stage, counters, percent, bytes) |
| `none` | no progress (`-bd`) |
| `json` | NDJSON `dgm.progress/1` events on stderr (§9.7) |

TTY detection is `is_tty(fd)` around `_isatty`/`isatty`; the CLI checks stderr
(fd 2). Progress never goes to stdout.

In `bar` and `plain` modes the CLI also prints short stage markers on stderr
(for example `scanning inputs...`, `opening archive...`) so long operations do
not look hung before the first progress event. In `json` mode no extra text
stage markers are added: only the existing `dgm.progress/1` events and
ordinary diagnostics are emitted.

In `json` mode stderr is not pure NDJSON: ordinary human-readable lines
(warnings, the final summary such as `Checked 1 block`, `dgm: extracted ...`)
still appear next to the progress events. Only lines that are JSON objects with
a `schema` field are `dgm.progress/1` events (§9.7); everything else is text.

Cancellation: the first Ctrl+C requests cancellation (`cancel` flag polled by
the core, which removes temporary files and returns `kInterrupted` → exit
130); a second Ctrl+C terminates the process immediately.

---

## 7. Errors

Human-readable diagnostics always use the prefixes

```
dgm: error: <message>
dgm: warning: <message>
```

and go to stderr. With `--json` errors are emitted as a `dgm.error/1` document
(§9.6) on stderr instead; `--json` affects errors reported after it has been
parsed, so put it first. Warnings keep the human prefix.

Parse errors are reported before help/version, except that an explicit
`--help` already seen during parsing wins. A missing command (`no_command`)
additionally prints the help text to stderr in text mode; in JSON mode only the
`dgm.error/1` document is emitted, never the help text.

An unexpected exception is reported as `dgm.error/1` with code
`internal_error` (or as `dgm: error:` in text mode); when the JSON progress
stream had already started, its `dgm.progress/1` `finish` event is emitted with
exit code 2 as well.

---

## 8. Exit codes

| Code | Name | Meaning |
|------|------|---------|
| 0 | ok | success (also `--help`/`--version`) |
| 1 | warning | completed with warnings (reserved; v1 returns 0 after a skip warning) |
| 2 | fatal | operation failed (I/O, format, codec, unsafe path, ...) |
| 3 | usage | bad command line or unsupported switch |
| 4 | password | password required or wrong |
| 5 | integrity | checksum mismatch |
| 130 | interrupted | cancelled (Ctrl+C) |

Core error mapping:

| `CoreError` | Machine name | Exit |
|-------------|--------------|------|
| `kOk` | `ok` | 0 |
| `kChecksumMismatch` | `checksum_mismatch` | 5 |
| `kInterrupted` | `interrupted` | 130 |
| `kIoError` | `io_error` | 2 |
| `kFormatError` | `format_error` | 2 |
| `kCodecError` | `codec_error` | 2 |
| `kUnsafePath` | `unsafe_path` | 2 |
| `kExists` | `exists` | 2 |
| `kDuplicateEntry` | `duplicate_entry` | 2 |
| `kUnsupportedEntry` | `unsupported_entry` | 2 |
| `kInvalidArgument` | `invalid_argument` | 2 |
| `kNotFound` | `not_found` | 2 |
| `kTooLarge` | `too_large` | 2 |
| `kOutOfMemory` | `out_of_memory` | 2 |

Parse/validation errors use `unknown_command`, `unknown_option`,
`missing_value`, `invalid_value`, `list_file`, `no_command` and exit 3.

---

## 9. JSON documents

Every document has a `"schema"` string of the form `dgm.<name>/<version>`.
Documents are compact JSON (no whitespace) emitted on one line. Field order is
not significant for consumers. String values are escaped; ill-formed UTF-8
(possible for raw-encoded TOC names) is replaced with U+FFFD so the document is
always valid JSON.

### 9.1 `dgm.list/1`

Response of `dgm l --json` (stdout).

| Field | Type | Meaning |
|-------|------|---------|
| `schema` | string | `"dgm.list/1"` |
| `command` | string | `"list"` |
| `archive` | string | archive path as given |
| `entries` | array of object | TOC entries in archive order, after filtering |
| `totals` | object | `entries` (int), `size` (int), `compressed` (int) |

Entry object:

| Field | Type | Meaning |
|-------|------|---------|
| `path` | string | full `/`-separated path inside the archive |
| `type` | string | `file`, `dir`, `symlink`, `hardlink` or `other` |
| `size` | integer | uncompressed size in bytes |
| `compressed` | integer | estimated compressed size in bytes |
| `mtime` | string or null | RFC 3339 UTC, e.g. `2026-01-02T03:04:05Z`; null when absent |
| `attr` | string | attribute column, e.g. `....A` |

### 9.2 `dgm.test/1`

Response of `dgm t --json` (stdout). A failure is reported as `dgm.error/1`
instead.

| Field | Type | Meaning |
|-------|------|---------|
| `schema` | string | `"dgm.test/1"` |
| `command` | string | `"test"` |
| `archive` | string | archive path |
| `status` | string | `ok` when every block was verified, `incomplete` otherwise |
| `ok` | boolean | `true`: the check itself succeeded (strict failures are `dgm.error/1`) |
| `blocks_checked` | integer | blocks decoded and checksummed (or without a checksum) |
| `blocks_unverified` | integer | blocks decoded but not checksummed (unsupported algorithm) |
| `bytes_checked` | integer | uncompressed bytes of `blocks_checked` |
| `checksums_complete` | boolean | `false` when at least one block was not verified |
| `entropy` | object | entropy backend counters (see below) |

`entropy` object:

| Field | Type | Meaning |
|-------|------|---------|
| `rans_backend` | string | `name()` of the rANS backend used for DGLZ v1 entropy decoding (`cpu`, `cuda`, ...) |
| `rans_accelerated_calls` | integer | rANS decode calls that ran on the accelerator |
| `dglz2_backend` | string | `name()` of the DGLZ2 block backend |
| `dglz2_accelerated_blocks` | integer | DGLZ2 blocks that ran on the accelerator |
| `vram_budget_bytes` | integer | resolved VRAM budget of the operation (0 when running on the CPU) |

### 9.3 `dgm.info/1`

Response of `dgm i --json`. With an archive (stdout):

| Field | Type | Meaning |
|-------|------|---------|
| `schema` | string | `"dgm.info/1"` |
| `command` | string | `"info"` |
| `archive` | string | archive path |
| `format_version` | integer | container version (6) |
| `min_reader_version` | integer | minimum reader version |
| `creator_name` | string or null | META creator |
| `creator_version` | string or null | META creator version |
| `compression_mode` | string or null | META compression mode |
| `os` | string | `windows`, `posix` or `unknown` |
| `created` | string or null | RFC 3339 UTC |
| `blocks` | integer | number of solid blocks |
| `entries`, `files`, `dirs`, `others` | integer | entry counts |
| `size` | integer | sum of file sizes |
| `compressed_size` | integer | sum of stored block sizes |
| `solid` | boolean | solid archive |
| `streamed` | boolean | created by streaming |
| `block_alignment` | integer | block alignment in bytes |
| `default_block_size` | integer | default block size in bytes |
| `codecs` | array of object | `id` (int), `name` (string), `version` (int) |

Without an archive the document describes the tool:

```json
{"schema":"dgm.info/1","command":"info","archive":null,"tool":{"name":"Digamma","version":"0.1.0","cuda":false},"resources":{"device":"auto","cpu_fallback":true,"vram_bytes":null}}
```

The `resources` object mirrors the requested limits (§4.3): `device` is
`auto`, `cpu`, `gpu` or `gpu:N`, `cpu_fallback` is a boolean and `vram_bytes`
is an integer or null. The text form prints the same values as
`resources: device auto, cpu-fallback yes, vram-limit none`.

### 9.4 `dgm.add/1`

Response of `dgm a --json` (stdout).

| Field | Type | Meaning |
|-------|------|---------|
| `schema` | string | `"dgm.add/1"` |
| `command` | string | `"add"` |
| `archive` | string | archive path |
| `items` | array of string | input paths after `@listfile` expansion, in command-line order |
| `ok` | boolean | `true` |

### 9.5 `dgm.extract/1`

Response of `dgm x --json` / `dgm e --json` (stdout).

| Field | Type | Meaning |
|-------|------|---------|
| `schema` | string | `"dgm.extract/1"` |
| `command` | string | `"extract"` or `"extract-flat"` |
| `archive` | string | archive path |
| `out_dir` | string | destination directory |
| `ok` | boolean | `true` |

### 9.6 `dgm.error/1`

| Field | Type | Meaning |
|-------|------|---------|
| `schema` | string | `"dgm.error/1"` |
| `code` | string | machine name (§8), or `not_implemented`, `internal_error` |
| `message` | string | human-readable detail |
| `exit_code` | integer | the process exit code |

Example:

```json
{"schema":"dgm.error/1","code":"invalid_value","message":"option '-so' is not supported yet","exit_code":3}
```

### 9.7 `dgm.progress/1`

One JSON object per line (NDJSON) on stderr while a command runs.

Common fields:

| Field | Type | Meaning |
|-------|------|---------|
| `schema` | string | `"dgm.progress/1"` |
| `event` | string | `start`, `progress` or `finish` |
| `command` | string | canonical command name (§3) |

`start`/`finish` events additionally carry `exit_code` (integer) on `finish`.
`progress` events carry:

| Field | Type | Meaning |
|-------|------|---------|
| `phase` | string | `pack`, `extract` or `verify` |
| `entries_done` | integer | entries (files for pack, blocks for verify) done |
| `entries_total` | integer | entries total |
| `bytes_done` | integer | bytes done |
| `bytes_total` | integer | bytes total |
| `block_index` | integer | block the event refers to |

```json
{"schema":"dgm.progress/1","event":"start","command":"add"}
{"schema":"dgm.progress/1","event":"progress","command":"add","phase":"pack","entries_done":1,"entries_total":2,"bytes_done":4096,"bytes_total":8192,"block_index":0}
{"schema":"dgm.progress/1","event":"finish","command":"add","exit_code":0}
```

### 9.8 Schema versioning

The version suffix (`/1`) is bumped only for incompatible changes. Within a
major version changes are **additive**: new optional fields, new `event`
values or new enum members may appear at any time. Consumers must ignore
unknown fields and unknown `event` values, and must not depend on field order.
Removing or retyping a field, or changing its meaning, requires a new version.

---

## 10. UTF-8 and Windows

The CLI converts the UTF-16 command line (`GetCommandLineW` +
`CommandLineToArgvW`) to UTF-8 before parsing via `fs::wide_to_utf8`. The
console output code page is switched to UTF-8. Internally every path, pattern
and message is UTF-8; conversion to the native encoding happens only at the
filesystem boundary (`fs::utf8_to_wide`).
