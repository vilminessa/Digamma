# 0006 DGLZ2 second-generation codec

- Status: Accepted
- Date: 2026-12-20

## Context

DGLZ v1 (`0x10`, `docs/DGLZ.md`) packs the six LZ token streams with rANS,
one static frequency table per stream per block. It is simple and bounded,
but two properties of real inputs are left on the table:

* **Distances repeat.** Most matches in text-like and structured data point
  at a distance already used by a recent match, yet v1 always spends the
  three D0/D1/D2 bytes per match (measurements: 5750 of 6865 matches in
  `prose_1m`, all matches in `a_1m`).
* **Literals have no context.** The literal stream is modelled as one
  memoryless distribution, even though the previous literal is a strong
  predictor of the next byte.

The constraints are fixed: archives written with `0x10` must stay readable
bit for bit; a corrupt payload must not drive allocations beyond a small
multiple of the block size; segments must stay independent so a future GPU
decoder can process them in parallel; and codec parameters already travel in
the TOC codec table, so no container change is needed.

## Decision

Add a second block codec, **DGLZ2**, registered as `codec_id = 0x11` with a
**version 2** parameter block (24 bytes, `src/codec/dglz2/params.hpp`). Its
normative bitstream is `docs/DGLZ2.md`.

* **Eight token streams.** LIT, LL, ML, D0, D1, D2, REP, and SLOT reserved
  for a future distance model. SLOT must not appear in v2; `dist_mode != 0`
  is `kUnsupported`.
* **REP distances.** A four-entry move-to-front state, initialised to
  `{1, 1, 1, 1}`. When the REP flag is on, every match carries one REP code:
  `0..3` reuse `rep[code]` (then move it to the front), `4` introduces a new
  distance written in D0/D1/D2 and shifts the state to
  `{distance, rep[0], rep[1], rep[2]}`. Reused distances make length-3
  matches worthwhile; new distances still need length 4.
* **LIT contexts with sparse tables.** The literal context is the top `k`
  bits of the previous literal (`prev_literal >> (8 - k)`, `k = lit_ctx_bits
  <= 3`, reset at every LIT segment). Tables are stored sparsely: a `2^k`-bit
  presence bitmap followed by one 256-entry table for each present context.
  A context selected during decoding without a table is `kCorrupt`.
* **A 4N raw-stream budget.** The decoder rejects a block whose total raw
  stream size exceeds `4 * N`. With `m <= N/3` matches the accounting is
  `LIT <= N`, `LL <= m + 1`, `ML = D0 = D1 = D2 = m`, `REP <= m`, i.e.
  `N + 6m + 1 <= 3N + 1 <= 4N`; the extra room over v1's `3N` covers REP.
* **Adaptive feature selection.** `Config::adaptive` (default on) lets the
  encoder drop REP and/or LIT contexts per block. Parameters describe the
  allowed set; the payload header flags record what was actually used, so the
  decoder needs no extra field. Blocks up to 512 KiB are encoded both ways
  and the strictly smaller payload wins (a tie prefers fewer features);
  larger blocks use heuristics calibrated on measurements instead of paying
  for two parses.
* **Compatibility, not replacement.** `0x10` is unchanged and remains the
  default codec of the CLI. DGLZ2 keeps the LZ token conventions (segments,
  `lz_value` lengths) and the rANS layer, adds its own match finder, parser and
  stream layout, and uses a version 2 payload header. Because the parameter
  block is mandatory (`params_required`), a DGLZ2 block without a TOC codec
  table entry is rejected with `kUnsupportedEntry`, and the TOC itself (which
  carries the table) can never be DGLZ2.

## Consequences

* Archives with many repeated distances shrink noticeably (REP removes the
  distance bytes), and the decoder stays simple: two extra stream slots (REP
  plus a reserved SLOT) and a bounded MTF state.
* LIT contexts cost at most eight tables per block and are only enabled when
  they pay off. On the current corpus set they usually do not, so auto mode
  commonly keeps REP or nothing - the feature stays available for data where
  it wins.
* The 4N budget and the existing per-field validation keep a corrupt block
  from allocating more than a small multiple of `N`.
* Two codecs must be maintained and tested against each other
  (`tests/unit/codec/dglz2`, round-trip and negative tests). `dgm` still
  writes DGLZ only: `--codec` is parsed but rejected until codec selection is
  implemented.
* Future work (SLOT distances, per-segment tables, a GPU LIT kernel) fits
  behind the same id and parameter block without another container change.

## Errata

- 2026-12-21: The version 2 parameter block header is
  `include/digamma/codec/dglz2/params.hpp` (its implementation is
  `src/codec/dglz2/params.cpp`), not `src/codec/dglz2/params.hpp`.
- 2026-12-21: The GPU LIT kernel is no longer future work: it exists in
  `src/cuda/kernels/rans_decode_lit.cu` / `rans_encode_lit.cu` with the host
  side in `src/cuda/rans_lit.cpp` and `src/cuda/dglz2_backend.cpp`. SLOT
  distances and per-segment tables remain future work.
- 2026-12-22: `--codec=<store|dglz|dglz2>` is implemented, so the note that
  `--codec` is parsed but rejected is historical. DGLZ v1 is still the default
  writer codec.
- 2026-12-23: Parameter block version 3 is accepted (the same 24 bytes): it
  adds the `SPARSE_TABLES` flag and the sparse frequency-table form (a 32-byte
  presence bitmap plus 2 bytes per present symbol) and widens `lit_ctx_bits` to
  0..8. Sparse tables are now the encoder default (`Config::sparse_tables =
  true`; `false` keeps the v2 dense layout), order-1 contexts (4..8) are
  implemented as an opt-in (`Config::lit_ctx_bits`, compact cum+coarse model,
  escape to context 0), and version 2 blocks stay readable.
- 2026-12-24: DGLZ2 (`0x11`) is now the default writer codec (params v3);
  DGLZ v1 (`0x10`) remains available with `--codec=dglz`. The earlier notes
  saying DGLZ v1 is still the default are historical.
