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
* **stdout carries data, stderr carries diagnostics.** Archive listings,
  extracted data and JSON responses go to stdout; errors, warnings, progress
  and help printed after a usage error go to stderr.
* The exit code (§8) is the primary machine-readable result; text messages are
  for humans and may change.

---

## 2. Grammar

```
dgm <command> [<archive>] [<items>...] [<switches>...]
```

* Switches may appear **anywhere**, including before the command. The first
  non-switch token is the command.
* After the command the first operand is the archive path, the rest are item
  names. `i` (info) does not need an archive; `h` is the help command.
* `--` ends switch parsing. The first positional token after it can still
  select the command when none was chosen yet; once a command is known every
  token is an operand, even one that starts with `-`.
* When the archive operand has no extension and the file does not exist,
  `.v6` is appended (`dgm a out` → `out.v6`). `--no-auto-ext` disables this.
* `@listfile` is expanded **only in operand positions** (never as an option
  value) and only before `--`: every non-empty line becomes an operand, never
  an option or a command. `@@name` is the literal operand `@name`. A list file
  that cannot be opened is a usage error (exit 3). Lines are UTF-8; CRLF and a
  UTF-8 BOM are tolerated.

---

## 3. Commands

Canonical long names are used in JSON documents and progress events.

| Short | Long           | Needs archive | Purpose |
|-------|----------------|---------------|---------|
| `a`   | `add`          | yes           | add files to the archive |
| `x`   | `extract`      | yes           | extract files with full paths |
| `e`   | `extract-flat` | yes           | extract files without paths |
| `l`   | `list`         | yes           | list archive contents |
| `t`   | `test`         | yes           | test archive integrity |
| `u`   | `update`       | yes           | update files in the archive |
| `d`   | `delete`       | yes           | delete files from the archive |
| `i`   | `info`         | no            | show archive information |
| `h`   | `help`         | no            | show help |

`h`/`help` is a command only in command position: `dgm a archive.v6 help`
treats `help` as an item name.

---

## 4. Options

Value forms are exact: a token matches an option name first, then one of the
separators listed below. Long names may be written with **one or two dashes**
(`-overwrite=skip` is `--overwrite=skip`; it is never read as `-o verwrite`).

| Option | Accepted forms | Notes |
|--------|----------------|-------|
| `-h`, `--help` | `-h`, `--help`, `-help` | show help |
| `--version` | `--version`, `-version` | show version |
| `-o DIR` | `-o DIR`, `-oDIR`, `-o=DIR` | output directory |
| `-mx=N` | `-mx=N`, `-mxN` | compression level 0..9 |
| `-x PAT` | `-x PAT`, `-x!PAT`, `-x=PAT`, `--exclude PAT`, `--exclude=PAT` | exclude pattern, repeatable |
| `-i PAT` | `-i PAT`, `-i!PAT`, `-i=PAT`, `--include PAT`, `--include=PAT` | include pattern, repeatable |
| `-si` | `-si` | read the archive from stdin |
| `-so` | `-so` | write extracted data to stdout (not supported in v1) |
| `-mmt` | `-mmt`, `-mmt=N`, `--threads=N` | `-mmt` alone = automatic thread count; `-mmt 4` is **not** accepted |
| `-y`, `--yes` | `-y`, `--yes`, `-yes` | same as `--overwrite=all` |
| `--overwrite=MODE` | `--overwrite=MODE`, `-overwrite=MODE` | `all`, `skip`, `rename`, `rename-new`, `none`, `ask` |
| `-q`, `--quiet` | `-q`, `--quiet`, `-quiet` | repeatable counter |
| `-v`, `--verbose` | `-v`, `--verbose`, `-verbose` | repeatable counter |
| `--json` | `--json`, `-json` | machine-readable output |
| `--progress=MODE` | `--progress=MODE`, `-progress=MODE` | `auto`, `bar`, `plain`, `none`, `json` |
| `-bd` | `-bd` | same as `--progress=none` |
| `--dry-run` | `--dry-run`, `-dry-run` | not supported in v1 |
| `--codec=NAME` | `--codec=NAME`, `-codec=NAME` | not supported in v1 |
| `-p[PASS]` | `-p`, `-pPASS`, `-p=PASS` | empty value = prompt later |
| `--password[=PASS]` | `--password`, `--password=PASS`, `-password[=PASS]` | same as `-p` |
| `--no-auto-ext` | `--no-auto-ext`, `-no-auto-ext` | do not append `.v6` |
| `--` | `--` | end of switches |

Repetition rules:

* Scalar options (`-o`, `-mx`, `--overwrite`, `--progress`, `--codec`,
  `--threads`, `-p`) keep the **last** value.
* `-q`/`-v` are counters. Both may be given; the effective verbosity is
  `verbose - quiet` and is decided by the command implementation.
* `-x` and `-i` accumulate in order. Excludes win over includes.

### 4.1 Switches not supported in v1

`-p`/`--password`, `--codec`, `-mmt=N`/`--threads=N`, `-so` and `--dry-run`
parse successfully but `validate()` rejects them with an explicit
`not supported yet` error and exit code 3 instead of silently ignoring them.
`-mmt` without a value is accepted (the thread count is automatic).
`-si` is accepted as the archive source for read commands (`x`, `e`, `l`, `t`,
`i`) but cannot be combined with an archive operand.

---

## 5. Overwrite modes

| Mode | Meaning |
|------|---------|
| `ask` | ask before replacing (default; interactive) |
| `all` | replace everything (`-y`/`--yes`) |
| `skip` | keep existing files |
| `rename` | save the new file under a generated name |
| `rename-new` | save the existing file under a generated name, then write |
| `none` | never replace; an existing destination is an error |

The v1 core only exposes a boolean overwrite during extraction: `all` maps to
`true`, `skip`/`none` to `false`; `ask`, `rename` and `rename-new` are resolved
by the CLI once extraction is wired up.

---

## 6. Progress

`--progress=MODE`:

| Mode | Behaviour |
|------|-----------|
| `auto` | `bar` when stderr is a terminal, `none` otherwise (default) |
| `bar` | a progress bar on stderr; downgraded to `none` when stderr is not a terminal |
| `plain` | one plain line per update on stderr |
| `none` | no progress (`-bd`) |
| `json` | NDJSON `dgm.progress/1` events on stderr (§9.4) |

TTY detection is `is_tty(fd)` around `_isatty`/`isatty`; the CLI checks stderr
(fd 2). Progress never goes to stdout.

---

## 7. Errors

Human-readable diagnostics always use the prefixes

```
dgm: error: <message>
dgm: warning: <message>
```

and go to stderr. With `--json` errors are emitted as a `dgm.error/1` document
(§9.3) on stderr instead; `--json` affects errors reported after it has been
parsed, so put it first. Warnings keep the human prefix.

Parse errors are reported before help/version, except that an explicit
`--help` already seen during parsing wins.

---

## 8. Exit codes

| Code | Name | Meaning |
|------|------|---------|
| 0 | ok | success (also `--help`/`--version`) |
| 1 | warning | completed with warnings |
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

Parse/validation errors use `unknown_command`, `unknown_option`,
`missing_value`, `invalid_value`, `list_file`, `no_command` and exit 3.

---

## 9. JSON documents

Every document has a `"schema"` string of the form `dgm.<name>/<version>`.
Documents are compact JSON (no whitespace) emitted on one line. Field order is
not significant for consumers.

### 9.1 `dgm.list/1`

Response of `dgm l --json`.

| Field | Type | Meaning |
|-------|------|---------|
| `schema` | string | `"dgm.list/1"` |
| `archive` | string | archive path as given |
| `entries` | array of object | TOC entries in archive order |
| `totals` | object | `entries` (int), `size` (int), `compressed` (int) |

Entry object:

| Field | Type | Meaning |
|-------|------|---------|
| `path` | string | full `/`-separated path inside the archive |
| `type` | string | `file`, `dir`, `symlink`, `hardlink` or `other` |
| `size` | integer | uncompressed size in bytes |
| `compressed` | integer | estimated compressed size in bytes |
| `mtime` | string or null | RFC 3339 UTC, e.g. `2026-01-02T03:04:05Z`; null when absent |
| `attr` | string | `format_attr` text, e.g. `....A` |

### 9.2 `dgm.info/1`

Response of `dgm i --json`.

| Field | Type | Meaning |
|-------|------|---------|
| `schema` | string | `"dgm.info/1"` |
| `archive` | string | archive path |
| `format_version` | integer | container version (6) |
| `archive_size` | integer | file size in bytes |
| `entries` | integer | number of TOC entries |
| `blocks` | integer | number of solid blocks |
| `uncompressed_size` | integer | sum of block payload sizes |
| `compressed_size` | integer | sum of stored block sizes |

### 9.3 `dgm.error/1`

| Field | Type | Meaning |
|-------|------|---------|
| `schema` | string | `"dgm.error/1"` |
| `code` | string | machine name (§8), or `not_implemented`, `internal_error` |
| `message` | string | human-readable detail |
| `exit_code` | integer | the process exit code |

Example:

```json
{"schema":"dgm.error/1","code":"invalid_value","message":"option '-mmt=N' is not supported yet (v1 is single-threaded)","exit_code":3}
```

### 9.4 `dgm.progress/1`

One JSON object per line (NDJSON) on stderr while a command runs.

| Field | Type | Meaning |
|-------|------|---------|
| `schema` | string | `"dgm.progress/1"` |
| `event` | string | `start`, `finish`; later also `progress` |
| `command` | string | canonical command name (§3) |
| `exit_code` | integer | only on `finish` |
| `items_done` | integer | reserved for `progress` |
| `items_total` | integer | reserved for `progress` |
| `bytes_done` | integer | reserved for `progress` |
| `bytes_total` | integer | reserved for `progress` |

```json
{"schema":"dgm.progress/1","event":"start","command":"add"}
{"schema":"dgm.progress/1","event":"finish","command":"add","exit_code":2}
```

### 9.5 Schema versioning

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
