# 0007 Media wrapper codec

- Status: Accepted and implemented (`0x12` registry, writer and reader support;
  payload v1 compatibility and v2 recipes 0/1)
- Date: 2026-12-22

## Context

The `.v6` container and the DGLZ/DGLZ2 block codecs are general-purpose: a block
is one opaque byte string compressed by one codec. Media payloads (images,
audio, video containers) differ in two ways:

* They usually arrive already compressed by a domain codec, so the useful
  compression is per media object, not per byte.
* The right treatment varies from block to block: a JPEG frame, an
  uncompressed PCM run and a text sidecar want different recipes.

The wire format is frozen (`docs/PARALLEL-DEVELOPMENT.md` §4): codec id, payload
layout, parameters and golden vectors change only by agreement, with an ADR and
a new codec id or params version. The codec id space reserves `0x12..0x1F` for
CPU codecs (`docs/FORMAT.md` §11), and codec parameters already travel in the
TOC codec table, so a new codec needs no container layout change.

Licensing adds a constraint (ADR 0005): many media codecs are copyleft or
proprietary, so only permissively licensed ones may ever be linked, and only
optionally.

## Decision

Use **`0x12`** as a **media wrapper** codec with a self-describing, versioned
payload. The normative payload rules are `docs/MEDIA.md`.

* **Self-describing and versioned.** Legacy payloads use `u8 version` 1; the
  writer emits version 2
  and `u8 flags` (reserved), then a varint entry count and the entry table.
  An unknown version, flag bit or recipe is `kUnsupported`: a reader never
  guesses at a layout it does not know.
* **Per-entry recipe.** Each entry carries `original_size`, a `recipe_id`, a
  recipe-specific header and a stream table (`raw_size`, `comp_size` per
  stream); the stream bytes follow the table. Recipe 0 means "the whole entry
  is one stream: a DGLZ2 payload, or the raw bytes when stored".
* **Parameters stay in the TOC.** The 24-byte parameter block of `0x12` is the
  DGLZ2 v2 block (`docs/DGLZ2.md` §3) - exactly the 24 bytes the container
  already carries for `0x11`. No new parameter grammar is introduced; a future
  recipe that needs different parameters describes them in its own recipe
  header inside the payload.
* **Recipe 0 is mandatory.** Every decoder implements it. The decoder is NOT
  required to support any other recipe: an unknown recipe id is
  `kUnsupported`.
* **STORE fallback.** Recipe 0's stream may be stored verbatim
  (`STREAM_STORED`). The encoder uses it when the DGLZ2 payload is not smaller
  than the input; the decoder always accepts it. Incompressible media is the
  normal case, and a wrapper that expands its input is worse than STORE.
* **Strict validation, bounded memory.** Every size is checked against the
  remaining payload and `max_block_size` before allocation. Sums must match
  exactly: raw outputs equal `original_size`, stream bytes equal the payload
  remainder, entries equal the block size. Trailing bytes are not padding and
  are rejected (`kCorrupt`).
* **External codecs only optionally.** A recipe wrapping an external media
  codec may only exist behind an optional build flag, for permissively
  licensed codecs, with the dependency recorded in `THIRD_PARTY_NOTICES.md`
  (ADR 0005). The CPU build and recipe 0 never depend on one.

* **Opt-in writer and capability.** Empty codec selection uses the current
  default codec (DGLZ2 after the master merge; DGLZ v1 was the default when
  this ADR was accepted). MEDIA is chosen only explicitly; the writer requires
  reader revision 7 when a compressed MEDIA recipe-0 or M2PN schema-1 block is
  committed, and revision 8 when schema 2 is committed. A MEDIA selection that
  produces only STORE blocks keeps the revision-6 minimum and omits the MEDIA
  table entry.
* **Bounded PNG transform.** Static PNG files with supported stored-DEFLATE
  streams can be planned into independent ranges, capped at the requested block
  target and 256 MiB. The additive RGB16 schema-2 layout is limited to static,
  non-interlaced, color-type-2, bit-depth-16 PNGs. The writer compares the full
  schema-1 recipe-1, schema-2 recipe-1 and recipe-0 payloads and keeps only a
  strictly smaller candidate.

## Consequences

* Media blocks can carry a recipe per block without touching the container
  layout; the wrapper is ~10 bytes of envelope for a stored entry and a few
  bytes more for a DGLZ2 one.
* Recipe 0 keeps the codec useful today (DGLZ2 over media data) and gives
  future recipes a home behind the same id, without reusing an id for a
  different meaning.
* Corruption cannot drive large allocations: the entry table is validated
  against the payload length before it is materialised, and stream sizes must
  add up exactly.
* A dedicated fuzz target (`tests/fuzz/fuzz_media_payload.cpp`) and golden
  vectors pin the parser and the stored envelope.
* Every supported recipe must be maintained and tested; dropping support for a
  recipe later is a format change, not a cleanup, because payloads in the wild
  may use it.

## Errata

- 2026-12-23: The inner parameter block is the DGLZ2 parameter block in
  version 2 or 3, not "v2" only (`docs/DGLZ2.md` §3). The decision - the media
  wrapper reuses the `0x11` parameter block and introduces no new parameter
  grammar - is unchanged.
