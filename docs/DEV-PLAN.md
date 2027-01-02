# Development plan

Status: active (2027-01-02). This is an execution plan; normative behavior stays in format/codec docs.

## Constraints

- CUDA-first for new GPU work; CPU/AMD only after stabilization and parity.
- Do not break wire format for existing codec ids (`0x10`, `0x11`). Old payloads/archives must remain readable.
- New semantics require a versioned params flag/field or a new codec id.
- No regressions in round-trip correctness, decoder safety, or ratio gate.
- Benchmarks/heavy CPU measurements run only on explicit request (sanity checks allowed when needed for a fix).

## Ownership

- Zone A (CUDA/infra): `src/cuda/**`, GPU build/CI, parity.
- Zone B (codec/encoder): `src/codec/**`, format/docs, parser/entropy.
- Shared (`src/core/**`, CLI, registry): coordinate before merge.

## Phase 0 - Stabilization (now)

Goal: make merged `master` operationally stable.

| ID | Work | Owner | Exit criteria |
|---|---|---|---|
| P0.1 | CUDA parity for `max/ultra/optimal` + `lit_ctx_bits=0/3/7` | A | CPU==GPU byte-for-byte on corpus; unsupported mode returns explicit `kDeclined` (no silent divergence) |
| P0.2 | Debug/CI time budget | A/B | Fast CI profile (Release/limited dglz2 set) + nightly/opt-in for optimal/max; `unit.codec.dglz2` no longer blocks normal Debug loop |
| P0.3 | Default-compatibility contract | B/docs | CHANGELOG/VERSIONING/CLI/docs state: default write = DGLZ2 params v3 (`lit_ctx_bits=7`, sparse), max default = optimal; documented v2-safe preset |
| P0.4 | Test hygiene | B | `writer_plan` checks no leak of its own snapshot dirs; MTF/optimal coverage preserved via env-gated/nightly |

## Phase 1 - Ratio wins without wire-format change (MVP)

Goal: improve ratio/speed on measured data without changing `0x11` wire format.

| ID | Work | Owner | Exit criteria |
|---|---|---|---|
| P1.1 | Precompressed fast-path (STORE/skip) | B | JPG/MP4/CR3/AVI/random no larger than now, compression faster, SHA-256 round-trip |
| P1.2 | Encoder-only cost/parse tuning | B | No >0.1% ratio regression on corpus; measured gain on text/PNG (A/B, MDE) |
| P1.3 | Bounded max/ultra/optimal-window trial | B | Measured gain with encode-time budget; default remains safe |
| P1.4 | Ratio gate on real test-data | B | Report raw/compressed/ratio/delta vs baseline and LZMA2 for fixed corpus; regression >0.5% blocks |

Expected: text +1-3%, PNG +1-3% (limited), already-compressed media ~0% ratio but faster.

## Phase 2 - Format improvements (medium)

Goal: structural ratio gains while keeping old readers safe.

| ID | Work | Owner | Exit criteria |
|---|---|---|---|
| P2.1 | LIT/REP/distance model (v3-safe) | B | v2+v3 readable; new payloads version-gated; gain measured |
| P2.2 | Dist slot coding (versioned/flagged) | B | Feature-gated; old format byte-identical; decoder safety/fuzz |
| P2.3 | PNG media pipeline coverage | B | Byte-perfect round-trip; unsupported PNG falls back; min_reader_version gating correct (schema1=v7, schema2=v8) |

## Phase 3 - Ratio leap (long)

Goal: approach LZMA2-class ratio on text/PNG.

| ID | Work | Owner | Exit criteria |
|---|---|---|---|
| P3.1 | New codec id (`0x13`) with stronger entropy/dist coding | A/B | New id only; old ids readable; CUDA decode plan |
| P3.2 | Domain transforms (PNG raw/hi-lo, byte-shuffle+delta, BCJ) | B | Measured gain per type; safe fallback |

## Metrics

- Correctness: SHA-256 round-trip, fuzz/property, v2/v3/old archives.
- Ratio: delta % per corpus vs baseline and LZMA2; no >0.1% regression; gains confirmed by MDE (micro >=3% @ MDE <=1.5%, e2e >=5% @ MDE <=2.5%).
- Speed/resources: encode/decode MB/s, p50/p95, RSS; no media slowdown.
- Compatibility: old readers/formats unaffected; new features gated.
