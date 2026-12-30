# Digamma archive format `.v6` — version 1 specification

Status: **normative**. This document is the source of truth for the `.v6`
container. Codecs (LZ + rANS) are specified separately; this document only
defines the container and how codec payloads are framed.

---

## 1. Conventions

* All multi-byte numbers are **little-endian**.
* Serialization is **explicit, field by field**. Casting a struct onto bytes
  (struct-cast) is never part of the format.
* Primitive field types:
  * `u8`, `u16`, `u32`, `u64` — unsigned integers of that width.
  * `i64` — 8 bytes, two's complement, little-endian.
  * `FourCC` — a `u32` stored little-endian, built from three ASCII mnemonic
    bytes and one class byte.
* `varint` — LEB128 for `u64`: **canonical**, at most 10 bytes, no overflow of
  `u64`. A non-canonical (overlong) encoding is invalid.
* `zigzag(i64 n) = (n << 1) ^ (n >> 63)` as an unsigned 64-bit value. Decoding is
  the inverse.
* `align(x, a)` rounds `x` up to a multiple of `a`; `a` is a power of two:
  `align(x, a) = (x + a - 1) & ~(a - 1)`.
* All offsets (`u64`) are **absolute** file offsets.
* `UINT64_MAX` (all bits set) is the sentinel for "absent / unknown". Its use is
  restricted as described in §4.4 and §5.

Terminology: **v1** in this document is revision 1 of the `.v6` container
family (`format_version = 6`). It is independent of codec versions: DGLZ
(`0x10`) is codec version 1 with parameter block version 1, DGLZ2 (`0x11`) is
codec version 2 with parameter block versions 2 and 3 (§11).

---

## 2. Magic numbers and version

| Name   | Bytes                           | Where |
|--------|---------------------------------|-------|
| magic1 | `D7 44 47 4D 0D 0A 1A 06`        | start of the archive (FileHeader offset `0x00`) |
| magic2 | `D7 44 47 4D 45 4E 44 06`        | Footer offset `0x00` |
| BLK    | `42 4C 4B 06`                   | block header offset `0x00` |

`format_version = 6` in v1.

### 2.1 Version policy

* `format_version` (together with the trailing `06` of the magic) identifies the
  **format family / generation**. It changes only on an incompatible redesign,
  not for additive evolution.
* `min_reader_version` is the **minimum reader revision this archive actually
  needs**, derived from the features the writer used. A v1 archive that uses no
  newer capability always carries `6`.
* A decoder accepts an archive when `format_version == 6` (the family it
  implements) **and** `min_reader_version <= reader capability`. The current
  reader capability is `8`; older readers reject archives that advertise a
  capability they do not implement.
* The writer's default for the field is the minimum its features require (`6`),
  not the reader capability. The two are separate constants so they can drift
  apart in later revisions.

---

## 3. Archive layout

```
+---------------------------+
| FileHeader (128 bytes)    |  offset 0
+---------------------------+
| META chunk (optional)     |  only when HDRF_META, starts at header_size
+---------------------------+
| zero padding              |
+---------------------------+
| Block 0                   |  block_start[0] = align(header_size + meta_total, block_alignment)
| Block 1                   |
| ...                       |
| Block N-1                 |
+---------------------------+
| TOC chunk (mandatory)     |  starts at toc_offset (8-aligned)
+---------------------------+
| BLKX chunk (optional)     |
+---------------------------+
| PATHX chunk (optional)    |
+---------------------------+
| Footer (64 bytes)         |  the last 64 bytes of the file
+---------------------------+
```

* Blocks start at multiples of `block_alignment`.
* META is **not** a tail chunk: when present it follows the FileHeader
  directly, before the blocks (§6.6, §10).
* The reference writer's tail order is: **TOC, BLKX, Footer**. `PATHX` is a
  readable possibility, not something the reference writer emits: it never
  writes a `PATHX` chunk (`pathx_offset = UINT64_MAX` in header and Footer),
  but a reader must still handle one as §6.6 and §9 describe. A reader uses
  the offsets from the Footer, not the physical order alone.
* The Footer is authoritative. Offset and count fields in the FileHeader are
  **hints** only; while streaming they may hold `UINT64_MAX`.
* `archive_size` from the Footer **must** equal the real size of the file.
* Nothing may follow the Footer in v1: the Footer is the last 64 bytes.

---

## 4. FileHeader (128 bytes)

### 4.1 Layout

| Offset | Size | Field                | Type | Meaning |
|-------:|-----:|----------------------|------|---------|
| `0x00` | 8    | `magic1`             | bytes | `D7 44 47 4D 0D 0A 1A 06` |
| `0x08` | 2    | `format_version`     | u16  | `6` |
| `0x0A` | 2    | `min_reader_version` | u16  | `6` |
| `0x0C` | 4    | `header_size`        | u32  | `128` (fixed, §4.5) |
| `0x10` | 8    | `flags_required`     | u64  | must be zero in v1 (§4.2) |
| `0x18` | 8    | `flags_optional`     | u64  | may be ignored (§4.3) |
| `0x20` | 8    | `toc_offset`         | u64  | hint in streaming |
| `0x28` | 8    | `blkx_offset`        | u64  | `UINT64_MAX` = absent |
| `0x30` | 8    | `pathx_offset`       | u64  | `UINT64_MAX` = absent |
| `0x38` | 8    | `total_size_original`| u64  | hint in streaming |
| `0x40` | 8    | `total_size_payload` | u64  | hint in streaming |
| `0x48` | 8    | `block_count`        | u64  | hint in streaming |
| `0x50` | 8    | `entry_count`        | u64  | hint in streaming |
| `0x58` | 4    | `block_alignment`    | u32  | default 4096 |
| `0x5C` | 4    | `default_block_size` | u32  | default 4 MiB |
| `0x60` | 4    | `creator_version`    | u32  | `major << 16 \| minor << 8 \| patch`; 1.0.0 = `0x00010000` |
| `0x64` | 4    | `header_crc32c`      | u32  | CRC32C over bytes `0x00..0x63` |
| `0x68` | 24   | `reserved`           | bytes| 24 zero bytes (§4.5) |

### 4.2 `flags_required`

**The v1 reader implements none of the required features, so it rejects any
non-zero `flags_required`** — unknown bits and the known bits below alike.
The bits are defined so future versions can negotiate them:

| Bit | Name             | Meaning |
|----:|------------------|---------|
| 0   | `HDRF_ENCRYPTED` | encrypted archive |
| 1   | `HDRF_MULTIVOLUME` | split into volumes |
| 2   | `HDRF_PATCH`     | incremental patch |
| 3   | `HDRF_FILTERS`   | pre-processing filters |
| 4   | `HDRF_DEDUP`     | deduplication |

In v1, `flags_required` is always `0`; `HDRF_ENCRYPTED` does not change that
(v1 has no encryption at all).

### 4.3 `flags_optional`

An **unknown bit is ignored**.

| Bit | Name             | Meaning |
|----:|------------------|---------|
| 0   | `HDRF_STREAMED`  | archive written as a stream |
| 1   | `HDRF_SOLID`     | blocks form one solid stream |
| 2   | `HDRF_META`      | META chunk present at `header_size` |
| 3   | `HDRF_PATHX`     | PATHX chunk present |
| 4   | `HDRF_BLKX`      | BLKX chunk present |
| 5   | `HDRF_FILE_HASHES`| per-file hashes present |
| 6   | `HDRF_NAMES_UTF8`| names are UTF-8 |

### 4.4 Sentinel rule

`UINT64_MAX` in `toc_offset`, `total_size_original`, `total_size_payload`,
`block_count` or `entry_count` is allowed **only** when `HDRF_STREAMED` is set.
Without that flag those fields must be real values.

For `blkx_offset` and `pathx_offset`, `UINT64_MAX` always means "absent"; while
streaming it may also mean "present, but its offset is not known in the header".

### 4.5 Header size and reserved bytes

In the v6 family the FileHeader is **exactly 128 bytes**: `header_size` must be
`128`. The 24 reserved bytes at `0x68..0x7F` are not an extension mechanism for
the header; a reader rejects any other `header_size` and any non-zero reserved
byte.

### 4.6 Informational fields

`total_size_original`, `total_size_payload`, `block_count` and `entry_count`
are **informational, implementation-defined hints**. A reader must not rely on
them. The authoritative sources and what the reference reader checks:

| Header field | Authoritative source | Checked by the reader |
|--------------|----------------------|-----------------------|
| `block_count` | BLKX payload size / 32 | if not `UINT64_MAX`, it must equal the BLKX count |
| `entry_count` | TOC `entry_count` | no (hint only) |
| `total_size_original` | TOC entries and EXTENTS | no (hint only) |
| `total_size_payload` | BLKX records | no (hint only) |
| `toc_offset`, `blkx_offset`, `pathx_offset` | Footer | a concrete header value must match the Footer (§5.3) |

---

## 5. Footer (64 bytes)

### 5.1 Layout

| Offset | Size | Field          | Type | Meaning |
|-------:|-----:|----------------|------|---------|
| `0x00` | 8    | `magic2`       | bytes| `D7 44 47 4D 45 4E 44 06` |
| `0x08` | 8    | `archive_size` | u64  | total size of the archive |
| `0x10` | 8    | `toc_offset`   | u64  | absolute offset of the TOC chunk |
| `0x18` | 8    | `blkx_offset`  | u64  | `UINT64_MAX` = absent |
| `0x20` | 8    | `pathx_offset` | u64  | `UINT64_MAX` = absent |
| `0x28` | 4    | `toc_size`     | u32  | `stored_size` of the TOC chunk |
| `0x2C` | 4    | `blkx_size`    | u32  | `stored_size` of the BLKX chunk |
| `0x30` | 4    | `pathx_size`   | u32  | `stored_size` of the PATHX chunk |
| `0x34` | 4    | `flags`        | u32  | low 32 bits of `header.flags_required` |
| `0x38` | 4    | `footer_crc32c`| u32  | CRC32C over bytes `0x00..0x37` |
| `0x3C` | 4    | `reserved`     | u32  | `0` |

### 5.2 Locating the Footer

A reader may scan for `magic2` from the end of the file in 64 KiB windows with
63 bytes of overlap. A candidate is **valid** only if:

1. its CRC32C is correct,
2. `archive_size` equals the real file size,
3. every offset and size fits inside `archive_size`.

The **first valid candidate from the end** is authoritative.

### 5.3 Precedence of presence and encoding signals

The Footer is authoritative and header flags are hints. On disagreement:

| Signal | Header | Footer | Behaviour |
|--------|--------|--------|-----------|
| TOC / BLKX / PATHX offsets | hint; `UINT64_MAX` = absent/unknown | authoritative | a concrete header value that differs from the Footer is a hard error; `UINT64_MAX` in the header is "unknown" and not a conflict |
| `flags_required` | authoritative | `flags` mirrors its low 32 bits | mismatch is a hard error |
| META presence | `HDRF_META` in `flags_optional` | — | META is read at `header_size` when the flag is set |
| NAME encoding | `HDRF_NAMES_UTF8` (hint) | — | the per-entry NAME `enc` byte is authoritative |
| counts and total sizes | hint | derived from TOC / BLKX | see §4.6 |

A reader must reject an archive whose Footer contradicts the FileHeader on
offsets or sizes. It must not reject on mere presence flags it does not need.

---

## 6. Chunks

### 6.1 Chunk header (32 bytes)

| Offset | Size | Field         | Type | Meaning |
|-------:|-----:|---------------|------|---------|
| `0x00` | 4    | `type`        | FourCC | chunk type |
| `0x04` | 2    | `version`     | u16  | chunk version |
| `0x06` | 2    | `flags`       | u16  | see §6.3 |
| `0x08` | 8    | `payload_size`| u64  | logical payload size |
| `0x10` | 8    | `stored_size` | u64  | physical size on disk |
| `0x18` | 4    | `crc32c`      | u32  | CRC32C over the stored payload |
| `0x1C` | 4    | `reserved`    | u32  | `0` |

After the header come `stored_size` payload bytes, then **zero padding** up to a
multiple of 8. The padding is not included in `stored_size` and not covered by
the CRC.

### 6.2 Payload and compression

* If `flags` bit 0 is **0**: `stored_size == payload_size` and the payload is
  stored verbatim (`STORE`).
* If `flags` bit 0 is **1**: the payload is compressed and starts with a codec
  frame:

  | Size | Field               | Type |
  |-----:|---------------------|------|
  | 2    | `codec_id`          | u16  |
  | 4    | `uncompressed_size` | u32  |

  `uncompressed_size` must equal the chunk's `payload_size`. The rest of the
  stored payload is the codec bitstream.

### 6.3 Chunk flags

| Bit | Name            | Meaning |
|----:|-----------------|---------|
| 0   | `CHF_COMPRESSED`| payload is compressed |

For a **critical** chunk an unknown flag bit is a hard error.

### 6.4 Chunk type registry

A type is the three ASCII mnemonic bytes plus a class byte: `0x00` = ancillary,
`0x80` = critical. Stored as a little-endian `u32` FourCC.

| Mnemonic | Bytes        | FourCC       | Class    | Purpose |
|----------|--------------|--------------|----------|---------|
| `META`   | `4D 45 54 00`| `0x0054454D` | ancillary| archive metadata |
| `TOC`    | `54 4F 43 80`| `0x80434F54` | critical | table of contents |
| `BLKX`   | `42 4C 4B 80`| `0x804B4C42` | critical | block index |
| `PATHX`  | `50 41 54 00`| `0x00544150` | ancillary| advisory paths |
| `CODX`   | `43 4F 44 00`| `0x00444F43` | ancillary| standalone codec table (not written in v1) |
| `ENCR`   | `45 4E 43 80`| `0x80434E45` | critical | encryption (not written in v1) |

* Only class bytes `0x00` (ancillary) and `0x80` (critical) are defined. Any
  other value of the class byte (the high byte of the FourCC) is a hard error.
* An **unknown critical** chunk is a hard error.
* `CODX` (`COD` + class `0x00`) is not written as a standalone chunk in v1. The
  only codec mechanism is the codec table inside the TOC (§8.3).
* Unknown **ancillary** chunks may be skipped only inside a structure that
  explicitly defines an extension point (unknown META keys, unknown EXTRA pids,
  unknown TOC pids below `0x8000`). The v1 tail is **closed** (§6.6): an unknown
  ancillary chunk in the tail is an error, not a skip.

### 6.5 Versions

In v1 the versions of `TOC`, `BLKX`, `PATHX` and `META` are `1`. For a critical
chunk a `version != 1` is a hard error.

### 6.6 Allowed tail chunks in v1

The tail between the block region and the Footer is **closed** in v1: exactly
TOC (mandatory), then BLKX when `block_count > 0`, then optional PATHX, in that
order, with only zero padding in between. Any other chunk in the tail is
forbidden.

| Chunk  | Required | Compression | Notes |
|--------|----------|-------------|-------|
| TOC    | yes      | STORE or DGLZ | |
| BLKX   | yes when `block_count > 0` | none | |
| PATHX  | no       | allowed | advisory |

META is **not** a tail chunk: it sits directly after the FileHeader at
`header_size` when `HDRF_META` is set (§3, §10).

A future version may open the tail by chaining chunks through their
`next_offset` (the end of a chunk including its padding). A v1 reader must not
follow such a chain.

### 6.7 Payload codecs by chunk type

Compression is framed the same way for every chunk (§6.2), but the codec table
that applies depends on the chunk:

| Chunk | Codec table | Compression |
|-------|-------------|-------------|
| TOC   | none: the TOC is what carries the table, so it is decoded with each codec's defaults (§8.3) | STORE or a codec that needs no parameters (DGLZ `0x10`) |
| META  | the TOC codec table | STORE or compressed |
| BLKX  | not applicable | none: `CHF_COMPRESSED` must be 0; the index is always stored |
| PATHX | the TOC codec table | STORE or compressed |
| Block payload (BLK) | the TOC codec table | per `codec_id` (§11) |

A payload whose codec needs parameters that the applicable table does not
provide is rejected with `kUnsupportedEntry` (§8.3). In particular the TOC
cannot use DGLZ2 (`0x11`), whose parameters are mandatory: a TOC compressed
with DGLZ2 is unreadable by construction.

---

## 7. Blocks

### 7.1 BLK header (32 bytes)

| Offset | Size | Field               | Type | Meaning |
|-------:|-----:|---------------------|------|---------|
| `0x00` | 4    | `magic`             | bytes| `42 4C 4B 06` |
| `0x04` | 4    | `block_index`       | u32  | 0-based, matches the BLKX order |
| `0x08` | 4    | `compressed_size`   | u32  | stored payload size |
| `0x0C` | 4    | `uncompressed_size` | u32  | 1 .. 1 GiB |
| `0x10` | 2    | `codec_id`          | u16  | see §11 |
| `0x12` | 2    | `flags`             | u16  | see §7.3 |
| `0x14` | 4    | `hdr_crc32c`        | u32  | CRC32C over bytes `0x00..0x13` |
| `0x18` | 8    | `payload_checksum`  | u64  | see §12 |

The payload starts at `offset + 32`.

### 7.2 BLKX record (32 bytes)

| Offset | Size | Field               | Type | Meaning |
|-------:|-----:|---------------------|------|---------|
| `0x00` | 8    | `offset`            | u64  | offset of the BLK header; payload at `offset + 32` |
| `0x08` | 4    | `compressed_size`   | u32  | |
| `0x0C` | 4    | `uncompressed_size` | u32  | |
| `0x10` | 2    | `codec_id`          | u16  | |
| `0x12` | 2    | `flags`             | u16  | |
| `0x14` | 4    | `checksum_alg`      | u32  | see §12 |
| `0x18` | 8    | `checksum`          | u64  | |

The BLKX payload is exactly `block_count * 32` bytes, one record per block in
`block_index` order.

### 7.3 BLK / BLKX flags

| Bit | Name             | Meaning |
|----:|------------------|---------|
| 0   | `BLKF_COMPRESSED`| payload is compressed |
| 1   | `BLKF_CHECKSUM`  | `payload_checksum` / `checksum` is meaningful |

An unknown bit is a hard error. The flag value in the BLK header and in the
matching BLKX record must be identical.

### 7.4 Block placement

```
block_start[0] = align(header_size + meta_total, block_alignment)
block_start[i] = align(block_start[i-1] + 32 + compressed_size[i-1], block_alignment)

toc_offset = align(block_start[last] + 32 + compressed_size[last], 8)   // block_count > 0
toc_offset = align(header_size + meta_total, block_alignment)           // block_count == 0
```

`meta_total` is the full on-disk size of the META chunk (`32 + stored_size` plus
padding) when present, otherwise 0.

`block_alignment` is one of `{512, 4096, 65536}`.

### 7.5 Solid stream

The concatenation of the uncompressed block payloads in index order is the
solid stream. Files reference ranges of it through `EXTENTS` (§8.7).

### 7.6 BLK / BLKX consistency

Every BLK header is cross-checked against the BLKX record at its index:

* `block_index` equals the record position; records are in block order.
* `compressed_size`, `uncompressed_size`, `codec_id` and `flags` are identical
  in the BLK header and in the BLKX record. A mismatch is corruption.
* The BLK `payload_checksum` equals the BLKX `checksum`.
* `checksum_alg` exists **only** in the BLKX record. It defines how `checksum`
  (and therefore the BLK copy of it) is computed over the **uncompressed**
  block payload (§12). The BLK header repeats the value, not the algorithm.
* `BLKF_CHECKSUM` with `checksum_alg = 0` is invalid (`kBadChecksumAlg`).
  Without `BLKF_CHECKSUM` both checksum fields are meaningless and ignored.
* The BLK header and its payload lie inside the file and before `toc_offset`,
  the header starts at a multiple of `block_alignment`, and consecutive blocks
  do not overlap.
* The BLKX payload is exactly `block_count * 32` bytes (§7.2); when the
  FileHeader `block_count` hint is not `UINT64_MAX` it must equal the BLKX
  count (§4.6).

---

## 8. TOC

### 8.1 Payload

After decompression the TOC payload is:

```
varint entry_count
varint codec_count
i64    time_base            // nanoseconds since Unix epoch, UTC
varint toc_flags
codec_table[codec_count]
entry[entry_count]
```

`time_base` is a fixed 8-byte `i64`, **not** a varint.

The TOC envelope is **not extensible**: a reader must reject trailing bytes
after the declared entries. Evolution happens through:

* `toc_flags` bits `32..63` (optional, ignored by older readers),
* new property pids (unknown pids below `0x8000` are skipped),
* the nested `EXTRA` field (§8.8).

### 8.2 `toc_flags`

| Bit | Name              | Meaning |
|----:|-------------------|---------|
| 0   | `TOCF_CODEC_TABLE`| set iff `codec_count > 0` |
| 1   | `TOCF_TIMES`      | timestamps present |
| 2   | `TOCF_HASHES`     | file hashes present |
| 3   | `TOCF_LINKS`      | link groups present |
| 4   | `TOCF_EXTRA`      | EXTRA fields present |
| 5   | `TOCF_NAMES_UTF8` | names are UTF-8 |

Bits `6..31` are **required**: an unknown bit there is a hard error.
Bits `32..63` are **optional**: unknown bits are ignored.

Consistency rules:

* `TOCF_CODEC_TABLE` is normative: it is set if and only if
  `codec_count > 0`. A mismatch is a hard error.
* The other defined bits are descriptive hints. The reference writer sets
  `TOCF_TIMES` and `TOCF_NAMES_UTF8` when it writes entries and does not
  maintain `TOCF_HASHES`, `TOCF_LINKS` or `TOCF_EXTRA`; a reader must not
  derive anything from them. The per-entry properties are authoritative
  (§5.3), and `NAME` carries its own `enc` byte.

### 8.3 Codec table

```
u16    codec_id
varint name_len
bytes  name                 // UTF-8, no NUL
varint params_len
bytes  params
```

* `codec_id` is unique within the table.
* `name_len` and `params_len` are at most 1 MiB.
* An unknown `codec_id` in the table is allowed; it is an error only when the
  codec is actually used.

Codec parameters (`lanes`, `scale_bits`, window, ...) are carried in `params`
of the TOC codec table. The compressed payload's own framing header does not
duplicate them, with one exception: the DGLZ/DGLZ2 payload header repeats
`segment_shift` (plus the LZ framing flags) as part of the LZ framing.

Authority per field:

* Parameters that exist only in the table (`lanes`, `window`, `lit_ctx_bits`,
  ...): the table is authoritative.
* Fields present in both places (`segment_shift` in DGLZ and DGLZ2): the
  payload header is authoritative for decoding - it defines `num_segments`.
  The table copy is descriptive. A producer must write the same value in both,
  and a mismatch is a format error by policy. The reference decoder currently
  uses the payload value and does not compare the two, so a reader must not
  trust the table copy.
* `uncompressed_size` exists only in the payload/chunk frame and must equal the
  block or chunk size.

Missing table entry:

* When the table has no entry for a codec, the codec's own defaults apply if it
  has any (DGLZ `0x10`: 8 lanes, `segment_shift = 16`, no extra window).
* A codec with **mandatory** parameters (DGLZ2 `0x11`) rejects a missing entry
  with `kUnsupportedEntry`; it must always appear in the table.
* The TOC itself cannot use the table (it is the table's carrier) and is
  decoded with defaults only (§6.7).

If the parameters and the payload disagree in a way the codec validates, the
codec reports an error.

### 8.4 Entry record

```
varint entry_len
bytes  entry_len            // TLV sequence
```

Each TLV item:

```
varint pid
varint size
bytes  size                 // value
```

* Unknown `pid >= 0x8000` is a hard error.
* Unknown `pid < 0x8000` is skipped.
* `entry_len` must not run past the end of the TOC payload.

### 8.5 Ordering and uniqueness

* Entries are in **pre-order**: a parent appears before its descendants and a
  subtree is contiguous.
* `PARENT` points to an **earlier** entry whose `TYPE` is `dir`.
* Root entries (no `PARENT`) form a forest.
* Two entries with the same `(PARENT, NAME)` pair are forbidden (byte-exact
  comparison).

### 8.6 Property registry

| pid  | Name             | Value encoding | Rules |
|-----:|------------------|----------------|-------|
| `0x01` | `TYPE`         | u8: 0 file, 1 dir, 2 symlink, 3 hardlink, 4 other | mandatory, exactly once |
| `0x02` | `NAME`         | u8 encoding + bytes (enc 0 = UTF-8, 1 = raw) | mandatory; `enc <= 1`; 1 byte .. 1 MiB; no NUL, no `/`; not `.` and not `..` (the byte rules apply to both encodings; the reference writer always writes `enc = 0`) |
| `0x03` | `PARENT`       | varint         | index of an earlier `TYPE=dir` entry |
| `0x04` | `MTIME`        | zigzag varint  | nanoseconds from `time_base` |
| `0x05` | `CTIME`        | zigzag varint  | |
| `0x06` | `ATIME`        | zigzag varint  | |
| `0x07` | `MODE`         | varint         | low 12 bits are permissions; `> 0x0FFF` forbidden |
| `0x08` | `DOS_ATTR`     | varint         | `<= 0xFFFFFFFF` |
| `0x09` | `SIZE`         | varint         | required for `file` |
| `0x0A` | `EXTENTS`      | see below      | required for `file` |
| `0x0B` | `FILE_HASH`    | u8 alg + 32 bytes | alg 1 = BLAKE3-256 |
| `0x0C` | `SYMLINK_TARGET`| u8 flags + bytes | `flags`: bit0 = target is absolute, bit1 = target is raw (not UTF-8), bits 2..7 reserved (writers emit 0, readers ignore them); no NUL; `<= 1 MiB` |
| `0x0D` | `LINK_GROUP`   | varint         | index of the first record of the group; required for `hardlink`; forbidden for every other type; must reference an earlier `TYPE=file` non-hardlink entry; chains are forbidden |
| `0x0E` | `EXTRA`        | nested TLV     | see §8.8 |
| `0x0F` | `UNSAFE_PATH`  | empty (`size = 0`) | advisory: marks a path that failed the writer's safety checks. The reference core does not act on it; `x`/`e` validate every path again before writing and refuse unsafe ones with `kUnsafePath` regardless of the marker |

### 8.7 EXTENTS

```
varint count
repeat count times:
    varint block_delta       // first: from 0; later: previous_block + block_delta
    varint offset_in_block
    varint length
```

Requirements:

* `length >= 1`. `0` is reserved and forbidden.
* `block < block_count`.
* `offset_in_block + length <= block.uncompressed_size`.
* Block indices are non-decreasing within a file.
* Runs of the same file inside one block do not overlap and move forward.
* `SIZE` equals the sum of all lengths.
* A file is the concatenation of its runs.
* A zero-length file has `count = 0` and `SIZE = 0`.

### 8.8 EXTRA

A nested TLV sequence. Known pids in v1:

| pid  | Name            | Value |
|-----:|-----------------|-------|
| `0x01` | `SOURCE_PATH` | u8 encoding + bytes (enc 0 = UTF-8, 1 = raw; same convention as META `SOURCE_ROOT`) |
| `0x02` | `WIN_REPARSE_TAG` | varint |
| `0x03` | `UNIX_UID`    | varint |
| `0x04` | `UNIX_GID`    | varint |
| `0x05` | `CREATOR`     | bytes |
| `0x06` | `COMMENT`     | bytes |

Unknown pids are skipped. EXTRA values are opaque to the container: their
inner structure (including the `SOURCE_PATH` encoding byte) is not validated by
the format layer. `SOURCE_PATH` is not written by default.

---

## 9. PATHX (ancillary, may be compressed)

After decompression:

```
varint count
repeat count times:
    varint entry_index
    varint path_len
    bytes  path              // relative, '/' separated, UTF-8
```

If `entry_index >= entry_count` the record is **ignored** (but still consumed).
PATHX is advisory: the TOC is authoritative and PATHX is not used for
extraction.

---

## 10. META

META lives at offset `header_size` when `HDRF_META` is set. Its full on-disk
size (`32 + stored_size` plus padding) participates in `block_start[0]`.

After decompression:

```
varint count
repeat count times:
    varint key
    varint len
    bytes  len
```

| Key    | Name                | Value |
|-------:|---------------------|-------|
| `0x01` | `CREATOR_NAME`      | UTF-8 |
| `0x02` | `CREATOR_VERSION`   | UTF-8 |
| `0x03` | `CREATED_NS`        | zigzag varint | nanoseconds since the Unix epoch (1970-01-01T00:00:00Z), UTC; signed; informational |
| `0x04` | `OS`                | u8: 0 unknown, 1 Windows, 2 POSIX |
| `0x05` | `COMMENT`           | bytes |
| `0x06` | `SOURCE_ROOT`       | u8 encoding + bytes (enc 0 = UTF-8, 1 = raw) |
| `0x07` | `COMPRESSION_MODE`  | UTF-8 text: `store`, `fast` or `max`; future values are allowed |

Unknown keys are skipped.

`CREATED_NS` is the wall-clock creation time in nanoseconds since the Unix
epoch, the same basis as the TOC `time_base`. It is informational: no other
field depends on it.

`SOURCE_ROOT` is the root directory the archive was created from, if
recorded. The encoding byte follows the same convention as `SOURCE_PATH`
(§8.8): `0` = UTF-8, `1` = raw bytes.

`COMPRESSION_MODE` is a UTF-8 text value rather than an enum: META is
ancillary metadata a reader may skip entirely, and a human-readable string
stays self-describing in diagnostics and logs. The reference writer emits
`store` for `-mx=0`, `fast` for `-mx=1..5` and `max` for `-mx=6..9`. Readers
treat it as opaque text and must accept unknown values (for example a future
`ultra`).

---

## 11. Codec registry

| Range        | Meaning |
|--------------|---------|
| `0x00`       | `STORE` — payload as-is. For a block `compressed_size == uncompressed_size` and `BLKF_COMPRESSED = 0`; for a chunk `CHF_COMPRESSED = 0`. |
| `0x01..0x0F` | reserved for CPU codecs |
| `0x10`       | `DGLZ` — LZ + rANS v1, see `docs/DGLZ.md`; parameters come from the TOC codec table (§8.3) |
| `0x11`       | `DGLZ2` — second-generation codec (REP distances, LIT contexts, adaptive feature selection), params v2/v3 (the same 24-byte block; the writer emits v3 by default and v2 stays readable), see `docs/DGLZ2.md`; the TOC codec table entry is mandatory |
| `0x12`       | `MEDIA` — versioned wrapper, payload v1/v2; recipe 0 uses DGLZ2 or stored bytes, recipe 1 handles planned static PNG stored-DEFLATE ranges (M2PN schema 1 or RGB16 schema 2), see `docs/MEDIA.md`; TOC codec table entry mandatory; compressed MEDIA recipe 0/schema 1 requires reader revision 7, schema 2 requires 8 |
| `0x13..0x1F` | reserved for CPU codecs |
| `0x20..0x2F` | GPU codecs |
| `0x30..0x3F` | experimental |

Codec ids are never reused for a different meaning.

The `codec_id` field is `u16` in the container, but only `0x00..0xFF` are
assigned today. Ids above `0xFF` are **reserved** until the codec API widens.

---

## 12. Integrity

CRC32C is Castagnoli: reflected, init `0xFFFFFFFF`, xorout `0xFFFFFFFF`,
reflected polynomial `0x82F63B78`.

Coverage:

| Structure | Bytes covered |
|-----------|---------------|
| FileHeader | `0x00..0x63` |
| Footer     | `0x00..0x37` |
| Chunk      | stored payload |
| BLK header | `0x00..0x13` |
| BLKX `checksum` | uncompressed block payload, using `checksum_alg` |

`checksum_alg`:

| Value | Algorithm |
|------:|-----------|
| 0 | none |
| 1 | CRC32C (u32 zero-extended to u64) |
| 2 | XXH3-64, seed 0 |
| 3 | BLAKE3-64 (first 8 bytes) |
| 4 | BLAKE3-32 |

A v1 writer uses `0` or `1`, `1` by default. The algorithm id lives only in
the BLKX record; the BLK header repeats the resulting checksum value, not the
algorithm (§7.6).

`checksum_alg` values `2..4` (XXH3-64, BLAKE3-64, BLAKE3-32) and `FILE_HASH`
algorithms other than `1` are **reserved, not implemented in v1**. When
`BLKF_CHECKSUM` is set with an algorithm the reader cannot verify, it skips the
check but must signal that outward (the reference reader sets
`BlockInfo::checksum_supported = false`; the CLI prints a warning). An unknown
`checksum_alg` never prevents decompression.

### 12.1 Verification levels by command

| Command (`dgm`) | What is verified |
|-----------------|------------------|
| `l` (list) | structures only: header/footer CRC, chunk framing and CRC, TOC/BLKX/META/PATHX syntax, offsets and bounds. Payloads are not verified. |
| `t` (test) | everything: structures plus block payload checksums and every decodable payload. |
| `x` (extract) | blocks are verified as they are extracted. |

---

## 13. Limits

| Limit | Value |
|-------|-------|
| `block_alignment` | `{512, 4096, 65536}` |
| `default_block_size` | 256 KiB .. 256 MiB, multiple of 4096 |
| block `uncompressed_size` | 1 .. 1 GiB |
| block `compressed_size` | `<= 0xFFFFFFFF` |
| `block_count` | `<= 134217727` |
| `entry_count` | bounded by the u32 `toc_size` |
| `toc_size`, `blkx_size`, `pathx_size` | `<= 0xFFFFFFFF` |
| `archive_size` | `<= 2^63 - 1` |
| name segment | `<= 1 MiB` |

---

## 14. Streaming

Streaming **writing** is possible: use the sentinel values plus
`HDRF_STREAMED`, accumulate TOC/BLKX, and write the Footer at the end.

Streaming **reading** from a pipe is **not supported in v1**: the reader needs
seekable input.

---

## 15. Out of scope for v1

* encryption, passwords, MAC
* multi-volume archives
* recovery records
* incremental archives
* deduplication
* shared dictionaries / filters
* ACL, xattr, alternate data streams
* sparse files
* special files (other than `TYPE = 4`)
* SFX
* compatibility with ZIP / tar
* Unicode normalization
* reading from a pipe
* data after the Footer
* a standalone `CODX` chunk
* compressed BLKX

Hardlinks **are** in scope: they are metadata (`LINK_GROUP`), not
deduplication.

The v1 reference extractor implements `file` and `dir` entries only: `x` and
`e` reject `symlink`, `hardlink` and `other` entries with `kUnsupportedEntry`.
The format carries their metadata; extraction support is not implemented.

---

## 16. Golden vectors

These byte strings are normative; an implementation must reproduce them
exactly, except for the informational `creator_version` field noted in §16.2.

### 16.1 CRC32C check value

```
crc32c("123456789") = 0xE3069283
```

### 16.2 Empty archive

`archive_size = 0x1070 = 4208` bytes:

* FileHeader: 128 bytes, `header_crc32c = 0x6F52865B`.
* Zero padding up to offset `0x1000`.
* TOC chunk: 32-byte header + 11-byte payload + 5 bytes padding.
* Footer: `footer_crc32c = 0xB9A7C32F`.

FileHeader hex:

```
D7 44 47 4D 0D 0A 1A 06 06 00 06 00 80 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 10 00 00 00 00 00 00 FF FF FF FF FF FF FF FF
FF FF FF FF FF FF FF FF 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 10 00 00 00 00 40 00
00 00 01 00 5B 86 52 6F 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
```

`creator_version` at FileHeader offset `0x60` is informational, not a format
constant: the vector was produced by creator 1.0.0 (`0x00010000`). A build with
a different tool version reproduces the vector with that field changed - and
therefore with a different `header_crc32c`.

TOC chunk header of the empty archive (11 zero payload bytes, padded to 16 on
disk, payload CRC `0xAAD1B6F8`):

```
54 4F 43 80 01 00 00 00 0B 00 00 00 00 00 00 00
0B 00 00 00 00 00 00 00 F8 B6 D1 AA 00 00 00 00
```

Footer hex:

```
D7 44 47 4D 45 4E 44 06 70 10 00 00 00 00 00 00
00 10 00 00 00 00 00 00 FF FF FF FF FF FF FF FF
FF FF FF FF FF FF FF FF 0B 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 2F C3 A7 B9 00 00 00 00
```

Explanation: `toc_offset = 0x1000`, `blkx/pathx = UINT64_MAX`, `toc_size =
0x0B`, `flags = 0`.

### 16.3 TOC with two entries

A directory `d` and a zero-length file `d/f.txt`. Payload, 40 bytes:

```
02 00 00 00 00 00 00 00 00 00 00 07 01 01 01 02
02 00 64 14 01 01 00 02 06 00 66 2E 74 78 74 03
01 00 09 01 00 0A 01 00
```

Interpretation: `entry_count = 2`, `codec_count = 0`, `time_base = 0`,
`toc_flags = 0`.

* Entry 0: `TYPE = 1` (dir), `NAME = "d"`.
* Entry 1: `TYPE = 0` (file), `NAME = "f.txt"`, `PARENT = 0`, `SIZE = 0`,
  `EXTENTS count = 0`.

Payload CRC32C `= 0x3FCD0B9F`. Chunk header:

```
54 4F 43 80 01 00 00 00 28 00 00 00 00 00 00 00
28 00 00 00 00 00 00 00 9F 0B CD 3F 00 00 00 00
```

---

## Appendix A. Reference implementation

The container layer lives in `include/digamma/format` and `src/format`:

| Header | Responsibility |
|--------|----------------|
| `constants.hpp` | magics, FourCC registry, flags, limits, `align_up`, `pad_to_8` |
| `errors.hpp` | `FormatError`, `Result<T>` |
| `serialize.hpp` | `BufferWriter` / `BufferReader` (explicit LE + varint) |
| `file_header.hpp` | FileHeader encode/decode |
| `footer.hpp` | Footer encode/decode and end-of-file search |
| `chunk.hpp` | ChunkHeader, chunk reading and STORE chunk building |
| `block.hpp` | BLK header, BLKX record and BLKX payload |
| `toc.hpp` | TOC model, encode/decode, extent validation |
| `metadata.hpp` | PATHX and META |
| `reader.hpp` | `ArchiveReader` (header → footer → tail chunks → blocks) |
| `byte_source.hpp` | `ByteSource` abstraction (span and file sources) shared by the format and core readers |
| `writer.hpp` | empty archive builder (`build_empty_archive`, `build_archive_no_blocks`) |
