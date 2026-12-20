# 0003 Block-based `.v6` container

- Status: Accepted
- Date: 2026-12-20

## Context

An archiver container has to serve several masters at once: streaming output
(where sizes are unknown while writing), random access (extract one file without
decoding everything), integrity checking, recoverability after truncation, and
future codecs. A single monolithic compressed stream serves none of them well.

## Decision

The `.v6` archive is a **block-based container** (normative in
`docs/FORMAT.md`):

* The file is `FileHeader | META? | blocks... | TOC | BLKX? | PATHX? | Footer`,
  with blocks starting at multiples of `block_alignment` (default 4096).
* **The Footer is authoritative.** It is the last 64 bytes of the file and
  carries the real offsets, chunk sizes and `archive_size`. Counts are not
  stored in the Footer: they are derived from the TOC and BLKX. The FileHeader
  offset and count fields are **hints** only and may be sentinels
  (`UINT64_MAX`) while streaming.
* Every block is self-describing: a `BLK` header carries `codec_id`,
  `uncompressed_size`, `compressed_size` and flags, and the `BLKX` chunk indexes
  them (offset, sizes, checksum). Blocks are **solid**: several files share one
  block, and the TOC extents map entries onto them.
* **Per-block codec**: the codec is selected per block through `codec_id`
  (`0x00` STORE, `0x10` DGLZ, `0x11` DGLZ2 as registered in
  `src/core/codec_registry.cpp`), and codec parameters live in the TOC codec
  table, not in the payload header.
* Integrity is layered: CRC32C over the header, footer, chunk payloads and block
  header, plus an optional block-payload checksum with an algorithm id.
* Nothing follows the Footer in v1, and the tail between the block region and
  the Footer is closed (only TOC, BLKX and PATHX, in that order).

## Consequences

* A reader opens an archive by finding the Footer, then trusting only its
  offsets; a streamed or partially written header never misleads it.
* A writer can stream: it emits sentinel hints, writes blocks as they fill, and
  patches the real values into the Footer at the end.
* Blocks can be compressed, decompressed and verified independently, which
  enables parallelism now and GPU offloading later.
* Per-block overhead (headers, index records, alignment padding) is paid for
  small files and small blocks; the solid block model amortises it.
* New codecs and checksum algorithms can be added per block without a format
  redesign, as long as the registry rules in `docs/FORMAT.md` §11 are kept.
* The TOC must be read into memory to resolve entries; it is bounded by the
  `u32` `toc_size` limit.
