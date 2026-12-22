# Roadmap

Where the compression work goes next: the ratio and speed tracks, the order in
which they are attempted, and the rules a change has to follow. It is a plan,
not a specification - the normative formats stay in [FORMAT.md](FORMAT.md),
[DGLZ.md](DGLZ.md), [DGLZ2.md](DGLZ2.md), [MEDIA.md](MEDIA.md),
[RANS.md](RANS.md) and [LZ.md](LZ.md). File ownership is in
[PARALLEL-DEVELOPMENT.md](PARALLEL-DEVELOPMENT.md).

Every claim below is either a measurement from the research reports or marked
as an estimate. The reports live in the PRs that produced them; this document
only records the conclusions and the gates.

## Where the ratio goes (measured)

- **text.txt (345 KiB).** The DGLZ2 payload is 6 381 B: frequency tables 48%,
  frame headers 31%, the segment directory 4.5%, and only 1 033 B of actual
  rANS data - already below the whole LZMA stream (1 196 B). The `.v6`
  container adds 4 387 B on top.
- **PNG.** The 25.6% gap against LZMA2 is a modelling gap, not a framing one:
  distances make up 55-72% of the rANS data, lengths 10-23%, literals 1-15%.

The shape of it: for small or already-structured inputs the fixed cost (tables,
frame headers, directory, container) dominates, while for image-like data the
distance and length models are the weak point.

## Ratio tracks

### 1. Encoder-only, `0x11`-compatible

Changes that improve the encoder without changing what a DGLZ2 decoder reads:

- cost-aware / REP-aware parse: an estimated +1.5-3% on text;
- parameter sweep for small blocks: `lanes = 4` (structural gain - frames are
  24.5%, lanes 14.5% and the directory 3.8% of the payload); `segment_shift = 0`
  is already the default and the sweep confirms it is never worse.

Gate: the MDE protocol below, per-corpus non-regression, and no more than 0.1%
worse than DGLZ1 `max`.

### 2. Params v3 under `0x11`

A new parameter-block version keeps the codec id and the payload family but
changes the models. Params v3 is accepted (the same 24 bytes, a
`SPARSE_TABLES` flag; v2 blocks stay readable):

- sparse frequency tables: **implemented** - a 32-byte presence bitmap plus
  2 bytes per present symbol, with one block-wide decision. Measured dense ->
  sparse payload sizes on the ratio set: `text_256k` 3566 -> 758, `json_256k`
  3740 -> 1050, `prose_256k` 6460 -> 4028, `prose_1m` 9785 -> 7067,
  `mixed_200k` 103565 -> 101221, `rep_records` 4726 -> 1528, `random_64k`
  66702 -> 66262, `text.txt` 4657 -> 2301 bytes; no corpus got worse. The
  writer default is still dense (`Config::sparse_tables = false`) until the
  gates approve the switch;
- order-1 literal contexts on `cum + coarse`: **next step** - reserved in v3
  (`lit_ctx_bits` 4..8, currently `kUnsupported`);
- `lenState` distance models;
- REP/new separation;
- per-segment LIT.

### 3. New entropy layer (`0x13`)

LZ plus a context-enriched semi-adaptive rANS: several tables per token class,
`scale_bits = 10`, slots + align, position-state lengths. Target ratio at or
above LZMA2 (`0.90-1.05x`) while keeping GPU decode. Fallback: a CPU-only
bitwise max mode under a separate id.

### 4. Transforms and filters

- byte-shuffle + delta for numeric arrays;
- BCJ filters for x86 and ARM64;
- PNG hi/lo decorrelation and JPEG lossless recompression (the media wrapper
  `0x12`, [MEDIA.md](MEDIA.md));
- a static dictionary as a read-only LZ window prefix.

## Speed tracks

- **CPU.** Parallel block writer/reader (ordered commit, bounded queue, one
  writer thread); match finder with SIMD + prefetch (1.15-1.35x); branchless,
  unrolled rANS encode (1.5-2x); SIMD across lanes in decode.
- **GPU.** LIT decode mapping redesign plus a persistent kernel; parallel
  reconstruction M4b (5-15x per block); decision kernel with little-endian
  compare and REP early reject (2-4x); pinned staging and merged round trips;
  device-resident token streams and model tables.
- **Memory and IO.** Fewer copies, arenas, LUT blocking, huge pages later;
  archive `mmap`, bigger buffers, write-combining, an async read pipeline; CLI
  stat caching.
- **Build.** LTO, then PGO, then AVX2 dispatch.
- **Methodology.** A/A plus MDE before any claim: a micro gain counts at
  >= 3% with MDE <= 1.5%, an end-to-end gain at >= 5% with MDE <= 2.5%.

## Milestones and order

0. Baseline first: the R11 benchmark on the Chorolith corpus (zstd-3 baseline,
   16 KiB-2 MiB blocks), registration of the media wrapper `0x12` in the
   container, and DGLZ2 as the write default once the gates pass.
1. Ratio quick wins: the encoder-only items of track 1 (sparse tables already
   landed with params v3).
2. Speed: the parallel block pipeline; then the GPU LIT, M4b and decision
   kernel work.
3. Params v3 entropy models (track 2), starting with order-1 contexts.
4. Decide on `0x13` by the measured gap to LZMA2.
5. Filters and media recipes; HIP extension points last.

## Rules

- The wire format is frozen for existing codec ids. A new model needs params
  v3 or a new codec id (see [FORMAT.md](FORMAT.md) §11 for the id ranges).
- Ownership zones follow
  [PARALLEL-DEVELOPMENT.md](PARALLEL-DEVELOPMENT.md); the media wrapper
  (`0x12`, [MEDIA.md](MEDIA.md)) and its tests belong to zone B.
- Every claim is measured or marked as an estimate. Reports live in the PR;
  this document only records decisions.
