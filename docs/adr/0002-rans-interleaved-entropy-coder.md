# 0002 rANS interleaved entropy coder

- Status: Accepted
- Date: 2026-12-20

## Context

The LZ layer turns a block into six token streams (literals, lengths, distances,
...). Those streams still need entropy coding, and the codec is the hot path of
both compression and decompression.

The project also targets GPU acceleration (`DIGAMMA_WITH_CUDA`, codec id range
`0x20..0x2F` is reserved for GPU codecs in `docs/FORMAT.md`). That rules out the
classic range coder / arithmetic coder design:

* A range coder carries **one** state through the whole stream. Symbol `n`
  cannot be decoded before symbol `n-1`, so there is no parallelism inside a
  segment at all.
* Its inner loop is branch-heavy (renormalisation depends on the state), which
  maps poorly to SIMD lanes and to GPU warps.
* Adaptive models add a feedback loop from the decoded symbol back into the
  model, which is even harder to parallelise.

## Decision

Use **rANS** (range Asymmetric Numeral Systems) with **interleaved lanes** as the
entropy coder (`src/codec/rans`, `include/digamma/codec/rans`):

* 32-bit state, byte renormalisation, `M = 2^12` (scale bits 12), lower bound
  `L = 2^23`; the parameters are runtime values so tests can use smaller ones.
* Symbol `i` is handled by lane `i mod N`, with `N = lanes` (default 8, up to
  32). The encoder walks the input backwards and writes per-lane regions; the
  decoder walks forwards with independent per-lane states.
* Each segment uses a **static** frequency table, normalised from the observed
  counts and serialised with the frame; decoding uses a lookup table
  (`DecodeTable`).
* The frame is `raw_size | state[lanes] | lane_len[lanes] | payload`, one frame
  per non-empty `(stream, segment)` slice (see `docs/DGLZ.md` §5).

## Consequences

* Lanes are independent by construction: the same code maps to SIMD lanes and to
  GPU threads, which is the reason for the choice.
* Integer-only arithmetic gives bit-exact results on every platform.
* Table-driven decoding is branch-light and cache friendly.
* Costs: a frequency table per segment (amortised by 64 KiB segments), the need
  to validate every table and length on decode, and a more involved encoder
  (backwards walk, per-lane output regions). All of that is contained in the
  codec layer behind `rans::encode` / `rans::decode`.
* A future GPU codec can reuse the same frame layout, so the container does not
  care which side produced the payload.

## Errata

- 2026-12-20: The Decision text says each segment uses a static frequency table
  "serialised with the frame" (and the Consequences repeat "a frequency table
  per segment"). That is wrong for the implemented DGLZ v1: there is **one**
  frequency table per token stream per block, stored in the payload before the
  segment directory; the per-segment frames carry only the rANS states, lane
  lengths and lane payload. The decision itself (rANS with interleaved lanes,
  static tables, lookup-table decoding) is unchanged; the normative layout is
  in `docs/DGLZ.md` §5-§6.
