# Data types and workloads

Which kinds of data Digamma compresses well, where it is weak, and what it does
not optimize. This is a practical guide, not a specification: the normative
formats live in [FORMAT.md](FORMAT.md), [DGLZ.md](DGLZ.md), [DGLZ2.md](DGLZ2.md),
[LZ.md](LZ.md) and [RANS.md](RANS.md).

Digamma is a lossless archiver, so every byte sequence round-trips. The question
is never *whether* a data type is supported, but *what ratio and speed* it gets.
Everything below is about the second question.

## 1. How to read this

**Ratio** is `original / compressed` (the benchmark convention, see
[bench/README.md](../bench/README.md)): higher is better, 1.0 means no gain
before per-block framing, below 1.0 means expansion. "Gain" is always relative
to a stated baseline, usually DGLZ v1 `max`.

Three confidence labels are used throughout:

- **measured** - a number from a benchmark run. Figures still traceable in the
  tree come from [DGLZ2.md](DGLZ2.md) §10.1 (heuristics calibrated by
  measurement) or from the output of the benchmark harness under
  `bench/results/` when present (that directory is gitignored, so it is not
  part of the checkout). Figures marked *measured in internal runs, not
  reproduced in-tree* were recorded during development and have no
  reproducible source in this repository. All of them are single figures from
  one machine, not confidence intervals.
- **from spec** - follows from the normative documents (framing sizes, limits,
  thresholds), often by simple arithmetic.
- **design expectation** - reasoned expectation from how LZ plus a static rANS
  model behaves on that class of data. No measurement for that class exists in
  this repository yet.

Caveats:

- Block size dominates many results (§3.1). A ratio for a 256 KiB block is not
  the ratio of a 256 MiB archive.
- Speed is a separate axis: DGLZ2 decodes at about 1.04x relative to DGLZ1 on
  the same corpora (measured in internal runs, not reproduced in-tree) -
  essentially the same decode cost, so the ratio gains of DGLZ2 are nearly free
  on the decode side.
- The benchmark harness in [bench/](../bench) is the place for real numbers: it
  compares whole archives, gates every trial on
  compress -> test -> decompress -> SHA-256 and reports medians with bootstrap
  confidence intervals.
- The archiver keeps a compressed payload only when it is strictly smaller than
  the input; otherwise the block is stored (`src/core/archive_writer.cpp`). So a
  "weak" class costs little in archive size, but still costs compression time.

Evidence used in this document: [DGLZ2.md](DGLZ2.md) §10.1 (adaptive feature
heuristics and their calibration), [DGLZ.md](DGLZ.md) §11 (framing overhead),
[LZ.md](LZ.md) §3 (limits), [FORMAT.md](FORMAT.md) §15 (out of scope),
[EMBEDDING.md](EMBEDDING.md) (API limitations),
`tests/unit/codec/dglz2/ratio_test.cpp` (informational ratio and speed report)
and, when present, the harness output under `bench/results/`.

## 2. Data-type matrix

| Data class | Works | Ratio (evidence) | Why | Recommendation |
|---|---|---|---|---|
| Text, prose, Markdown (EN/RU) | yes | DGLZ1 on repository text: 2.81x `fast`, 2.95x `max`; DGLZ2 auto: +13.9% on `prose_1m`, +16.2% on `prose_4m` over v1 `max` (measured in internal runs, not reproduced in-tree) | long repeated words and phrases; distances repeat, so REP pays | `max` preset for ratio, `fast` for speed |
| Source code | yes | between prose and JSON (design expectation; `repo-src` is in the bench set) | repeated identifiers, includes, boilerplate | `max` preset |
| JSON, logs, structured text | yes | no published figure; on `json_1m` REP loses and auto mode disables it (from spec, calibrated by measurement, DGLZ2.md §10.1) | keys and punctuation repeat, but distances vary more than in prose | keep DGLZ2 adaptive mode on |
| Highly redundant data (zeros, repeated arrays, sparse runs) | yes | very high (design expectation); `a_1m`: 4,264 B -> 2,848 B vs v1 max, +33.2% (measured in internal runs, not reproduced in-tree); single-symbol streams collapse to no renorm bytes (from spec, DGLZ.md §11) | distance-1 matches and long match lengths | any preset |
| Numeric arrays (f64, u32, CSV tables) | yes | layout-dependent (design expectation); no number recorded | byte-oriented LZ sees repeating high bytes, not mantissas | measure per layout; pre-delta/transpose outside the codec |
| Binaries / executables | yes | modest (design expectation); `bin-exe` is in the bench set | code repeats, but alignment, immediates and mixed sections dilute it | `max` preset; expect text-level ratios only on string/resource parts |
| Mixed blocks | yes | per block (design expectation); DGLZ2 adapts features per block (from spec §10.1) | one model per stream per block; heterogeneity costs | group similar files/sections in one block |
| Already-compressed data (png, zip, zstd/gzip streams) | yes, round-trips | ~1.0 (design expectation; `precompressed-2m` exists for this) | no matches to find, entropy near uniform | rely on the STORE fallback; do not expect gain |
| Encrypted data, random bytes | yes, round-trips | ~1.0; `random_4m`: 4,224,601 B (v1 max) -> 4,196,504 B (v2 auto), +0.7% (measured in internal runs, not reproduced in-tree) | incompressible | STORE |
| Small blocks (16 KiB - 2 MiB) | yes | overhead-dominated (from spec); 256 KiB of text: no DGLZ2 gain over v1 before sparse tables (measured in internal runs, not reproduced in-tree; sparse tables cut the table cost, so this needs re-measuring) | framing per block, per stream and per segment; short match history | use blocks of several MiB; STORE for tiny inputs |

The bench manifest ([bench/corpora.json](../bench/corpora.json)) has a corpus
for most rows: `zeros-8m` (redundant), `rand-8m` (random), `text-repo`,
`text-big-8m`, `text-ru-1m` (text), `repo-src` (code), `small-files` (many small
files), `numeric-8m` (f64 sine, u32 counters, CSV), `precompressed-2m`
(zlib-wrapped random bytes), `bin-exe` (executables and DLLs) and `mixed-16m`
(mixed blocks); `enwik8` and `silesia` are optional downloads. The DGLZ2
ratio/speed report uses its own deterministic corpora (`prose_1m`, `prose_4m`,
`json_1m`, `a_1m`, `random_4m`, ...).

## 3. Weak spots

### 3.1 Small blocks

DGLZ framing is per block, not per file (from spec, DGLZ.md §11): a 16-byte
header, one frequency table per non-empty stream (in DGLZ2 also per LIT
context) - 512 bytes in dense form, or a 32-byte bitmap plus 2 bytes per
present symbol in the sparse form of DGLZ2 params v3 - an 8-byte catalog entry
per (stream, segment), and a frame header of
`4 + 8 x lanes` bytes (68 with the default 8 lanes) per non-empty
(stream, segment). Concretely: a 1-byte block produces a 1192-byte DGLZ payload
(from spec; the `single_byte` test matches it), and a 4 MiB block with all six
streams busy in every 64 KiB segment spends 32,272 bytes, about 0.77%, on
framing (from spec, DGLZ.md §11).

Sparse tables are the DGLZ2 default since params v3
(`Config::sparse_tables = true`): on `text.txt` (345 KiB) the archive dropped
from 10768 to 6656 B (-38.2%) and the payload from 6381 to 2266 B (-64.5%); the
sparse gate asserts that no corpus gets worse.

Below a few MiB the fixed cost and the shorter match history eat the gain.
Before sparse tables, on 256 KiB of text DGLZ2 gave no gain over v1 `max`
(measured in internal runs, not reproduced in-tree); sparse tables cut the
table cost a lot (`text_256k` payload 3566 -> 758 B), so that 256 KiB point
needs re-measuring against v1 `max`.
The 16 KiB - 2 MiB range is largely unmeasured; treat the matrix as the shape,
not the number.

Adaptivity and block size (from spec, DGLZ2.md §10.1): blocks up to 512 KiB are
encoded twice - once with all requested features, once without - and the
strictly smaller payload wins (a tie prefers fewer features). Larger blocks do
not guess: the encoder estimates the payload size of every allowed REP × LIT_CTX
combination from the token histograms (Shannon entropy per stream, per context
for LIT, plus the framing cost it always pays - the table cost (512 bytes dense,
or a 32-byte bitmap plus 2 bytes per present symbol when sparse is allowed), an
8-byte directory record for every (present stream, segment) pair (empty
segments included), a `4 + 8·lanes` frame header only for a non-empty pair,
and the LIT bitmap). The estimate replaces the heuristic
only when it beats the second-best combination by **at least 0.3%**; otherwise
the heuristic decides: REP only when every match is a repeat, or when there are
at least 256 repeat matches and they are at least half of all matches; LIT
contexts only when `N >= 1 MiB`, there are at least 64 KiB of literals and the
number of present contexts `C` is `2 <= C <= 6` (one context is equivalent to no
contexts, and above six the per-context tables (512 B each in dense form) do
not amortize). For order-1 (`k >= 4`) the heuristic is skipped: the estimate
always decides. The
chosen combination is packed exactly once
(`src/codec/dglz2/dglz2.cpp`, `docs/DGLZ2.md` §10.1).

Note that many tiny files are not many tiny blocks: the archiver concatenates
entries into solid blocks, so small files share match history and tables inside
one block. The weakness applies when the block API is called per small file, or
when the block size is set very small.

### 3.2 Already-compressed data

PNG, ZIP, zstd/gzip streams, JPEG, MP4 and friends are the output of another
entropy coder: their bytes are close to random, and LZ finds only occasional
repeats (headers, padding, duplicated metadata). The codec parses them like any
other input and spends the CPU; the archiver then keeps the compressed payload
only if it is strictly smaller, otherwise it stores the block. The
`precompressed-2m` corpus exists in the bench set exactly to exercise this
STORE fallback ([bench/README.md](../bench/README.md)).

There is no precompressed-content detection in the codec: it does not unpack a
gzip stream, reverse a PNG filter, or skip the LZ parse based on a quick entropy
estimate.

### 3.3 Random and encrypted data

Encrypted or truly random bytes cannot be compressed by any lossless coder.
Measured: `random_4m` 4,224,601 B (v1 max) -> 4,196,504 B (DGLZ2 auto), +0.7%
(measured in internal runs, not reproduced in-tree); both are close to ratio
1.0, i.e. no real compression. DGLZ2's small
win comes from framing and the entropy model, not from matches.

Practical rule: use STORE for data whose entropy estimate is already high; the
only thing worth optimizing there is the time spent deciding.

### 3.4 Mixed and heterogeneous blocks

Each block gets one set of frequency tables per stream (in DGLZ2, per LIT
context), one match finder and one parser. A block that mixes text, floats and
machine code is modelled as one source: the text part pays for the flat literal
distribution of the float part. DGLZ2's adaptivity is per block, not per
segment ([DGLZ2.md](DGLZ2.md) §10.1); `mixed-16m` covers this shape in the bench
set.

Two more limits matter here (from spec, [LZ.md](LZ.md) §3): the maximum match
distance is 16 MiB (24-bit distance field), so a block much larger than that
cannot reference its early bytes from its end; and blocks are independent, so no
reference crosses a block boundary.

## 4. Domain notes

### 4.1 Minecraft region files (.mca) and NBT

A region file is a header plus 4 KiB sectors; in practice each chunk payload is
NBT compressed with zlib (the region format records a compression scheme per
chunk). From the codec's point of view:

- Raw `.mca`: mostly already-compressed chunk streams - see §3.2. Expect ~1.0 on
  chunk payloads; the free wins are the zero padding between sectors and
  repeated chunk headers. (design expectation; no `.mca` measurement in this
  repository)
- Decompressed NBT: tag names and IDs repeat, palettes and long arrays
  dominate, and block-state arrays are highly redundant - text-like or better.
  (design expectation)
- Recommendation for Chorolith: if the pipeline allows it, decompress chunks
  and feed NBT (or the array dumps) to the codec; keep raw `.mca` blocks as
  STORE. If `.mca` must be kept whole, expected ratio comes from padding, not
  from chunk data.

### 4.2 Zarr chunks

Whether a Zarr chunk compresses depends on how it is stored:

- With a chunk codec (zstd, blosc/lz4, gzip): precompressed, §3.2, expect ~1.0.
- Raw chunks: ordinary numeric arrays (§4.6). DGLZ works on bytes, so it sees
  the dtype layout: for little-endian f64 the exponent/sign bytes repeat while
  low mantissa bytes look random; integer indices, coordinate arrays and masks
  compress much better. Struct-of-arrays layouts (one field per contiguous
  section) beat array-of-structs.
- Chunk shape matters as much as dtype: a chunk whose rows interleave fields
  many times gives LZ short, hard matches.

(design expectation; no Zarr measurement in this repository)

### 4.3 JSON, logs and structured text

A strong class: keys, punctuation and whitespace repeat, and indentation gives
literal runs with predictable structure. One measured nuance: in `json_1m` REP
loses (4460 -> 5156 B without contexts), so the adaptive encoder turns it off
([DGLZ2.md](DGLZ2.md) §10.1). DGLZ2 auto mode is the right choice; forcing REP
can lose.

### 4.4 Text and source code

The strongest large class. Prose has repeated words, phrases and distances;
UTF-8 Cyrillic doubles bytes per character but keeps the same redundancy
structure. Measured DGLZ1: 2.81x `fast` / 2.95x `max` on repository text; DGLZ2
adds +13.9% / +16.2% on 1 MiB / 4 MiB prose over v1 `max` (measured in internal
runs, not reproduced in-tree). Source code behaves like prose with more
repetition (design expectation).

The `max` preset is the ratio choice (deeper hash chains, two lazy steps);
speed scales roughly with match-finder depth.

### 4.5 Binaries and executables

Medium. x86-64 code repeats instruction sequences and alignment padding, but
immediates, relocations and mixed sections (code, resources, strings) flatten
the histogram; the 16 MiB window is ample for a DLL. Expect clearly below text
(design expectation). DLLs contain compressible strings and resources, so a
whole-DLL ratio can beat a pure-code ratio.

### 4.6 Numeric arrays

Medium, and strongly layout-dependent (design expectation):

- Ascending u32 counters (little-endian): the low byte changes every element
  while the upper bytes stay constant - very compressible.
- f64 sine: sign/exponent and top mantissa bytes repeat smoothly, low mantissa
  bytes are close to noise - moderate.
- CSV tables of decimal numbers: text class, good.
- Interleaved fields per row (x, y, z per vertex) break locality; transposing
  to one column per field before compression usually helps a lot.

The codec has no delta filter and no byte shuffle: it compresses the bytes as
given. Preprocessing (delta, transpose, byte-plane split) is the caller's job,
and it stays lossless only with the inverse applied after decompression.

## 5. What is not optimized

This is not the same as "not supported": every class in §2 is supported and
round-trips. These are deliberate gaps, from [FORMAT.md](FORMAT.md) §15 ("Out of
scope for v1"), [EMBEDDING.md](EMBEDDING.md) ("Limitations"),
[DGLZ2.md](DGLZ2.md) §15 and the current implementation:

| Gap | Effect on data types |
|---|---|
| No deduplication | identical files/blocks are compressed independently; one copy is never referenced from another |
| No delta filters / byte shuffle | numeric and tabular arrays are compressed as raw bytes (§4.6) |
| No shared dictionaries across blocks | every block starts with empty match state and fresh tables; small blocks cannot borrow from earlier ones |
| No solid compression between blocks | "solid" in `.v6` means many entries in one block; blocks never share history |
| No Unicode normalization | byte-exact matching only: NFC vs NFD text shares fewer matches ([FORMAT.md](FORMAT.md) §15) |
| No sparse-file representation | holes are not encoded as holes ([FORMAT.md](FORMAT.md) §15) |
| No precompressed or executable transforms | no gzip/PNG recompression, no BCJ/x86 filter (§3.2) |
| 16 MiB distance window, 1 MiB match limit | no long-range references inside huge blocks; encoder matches are capped |
| Optimal parse not on by default | the production configuration uses the lazy parser; the windowed DP is opt-in (`ParseMode::kOptimal`) ([DGLZ2.md](DGLZ2.md) §15) |
| No C ABI | API-level, not data-type-level: the public interface is C++20 only |

FORMAT.md §15 additionally lists encryption, multi-volume archives, recovery
records, incremental archives, ACLs/xattrs and SFX - container-level features
with no bearing on how well a given byte stream compresses.

## 6. Guidance for codec optimization work

### 6.1 Where to improve

- **Context modelling of literals.** DGLZ2's LIT contexts rarely pay off on the
  current corpora: the literal stream is either small or already has 8
  contexts, so auto mode usually keeps only REP or nothing
  ([DGLZ2.md](DGLZ2.md) §10.1, from spec). A richer context (order-2,
  position-aware, mixed) is the most promising direction for text, JSON and
  mixed blocks.
- **Small blocks.** Per-stream and per-segment framing dominates below a few
  MiB (§3.1). Options: per-segment tables (the `TABLE_PER_SEGMENT` flag is
  reserved for this), cheaper frame headers, or sharing tables across small
  blocks.
- **Numeric data.** A lossless pre-filter (delta, byte-plane split) before the
  codec, or a literal context keyed on position modulo the element width.
- **Precompressed detection.** A cheap entropy estimate to skip the LZ parse
  and go straight to STORE: a speed win, not a ratio win.
- **Mixed blocks.** Per-segment tables or a block splitter that groups
  homogeneous regions would help more than parser tuning.

### 6.2 Where not to bother

- Random and encrypted data: no model helps; STORE is the answer (§3.3).
- Already-compressed streams: at most skip them faster (§3.2).
- Very small inputs (below ~16 KiB): framing is larger than most plausible
  gains; STORE.
- Ratio work on zeros-like data: already near the entropy limit.

### 6.3 Measure first

`tests/unit/codec/dglz2/ratio_test.cpp` prints a v1/v2 table and decode timings;
its hard assertions are on compressed sizes (a 2% non-regression bound and a
>=5% win on `prose_1m`), plus the requirement that every payload compresses
successfully - it does not compare decoded bytes with the input. It also prints
the sparse/dense gate (sparse must never be larger) and the order-1 report for
`k = 3/4/8`. Across the
measured set, adaptive DGLZ2 was never worse than v1 `max` by more than 0.1%
(measured in internal runs, not reproduced in-tree). The real harness is
[bench/](../bench) (`run_bench.py`), which gates every trial on compress ->
test -> decompress -> SHA-256. Use it before drawing conclusions: the numbers
in this document are sparse points, and several classes are covered only by
design expectations.
