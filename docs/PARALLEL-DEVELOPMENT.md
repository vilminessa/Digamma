# Parallel development

Digamma is developed in parallel in two places at once: a CUDA-first branch that
takes DGLZ2 all the way to a full GPU path on NVIDIA hardware (zone A), and a
branch on another machine that does the CPU/AMD adaptation and compression
optimisation for different data types (zone B). This document is the ownership
contract between them: which files each branch may change, what is frozen, and
how changes are merged without conflicts.

It complements [ARCHITECTURE.md](ARCHITECTURE.md) (layers and extension points)
and [CONTRIBUTING.md](../CONTRIBUTING.md) (build, style, PR workflow). The
normative format rules stay in [FORMAT.md](FORMAT.md), [DGLZ.md](DGLZ.md) and
[DGLZ2.md](DGLZ2.md); this document never overrides them.

## At a glance

| Area | Owner |
|---|---|
| `src/cuda/`, `include/digamma/cuda/`, `tests/unit/cuda/` | A |
| `include/digamma/codec/dglz2/backend.hpp` (the seam interface) | A |
| `src/core/accel.cpp`, `cmake/DigammaCudaSupport.cmake`, `src/cuda/CMakeLists.txt` | A |
| `src/codec/{lz,rans,dglz,dglz2}/`, matching `include/digamma/codec/...` | B |
| CPU adapters behind the seam; future (planned, not in the tree): HIP adapters, `src/hip/`, `cmake/DigammaHipSupport.cmake` | B |
| `tests/unit/codec/`, `tests/roundtrip/`, `bench/`, algorithm sections of the codec docs | B |
| `src/codec/media/`, `include/digamma/codec/media/`, `tests/unit/codec/media/`, `docs/MEDIA.md`, fuzz target `media_payload` | B |
| Wire format, public API, root build files, `README.md`, `CHANGELOG.md`, `docs/EMBEDDING.md`, `tests/consumer/` | shared, frozen |

## 1. Principle

- **One zone, one owner at a time.** A file listed under a zone is changed by
  that zone's owner; the other branch treats it as read-only.
- **Default: shared and read-only.** Anything not explicitly listed in a zone
  (§2/§3) is shared: change it only through the shared/frozen process of §4.
- **Contested files change only through an agreed PR.** Anything outside your
  zone - and everything in §4 - is changed by an explicit, reviewed pull
  request, never by a drive-by edit inside an unrelated PR.
- **The wire format is frozen.** The payload layout, the 24-byte params, the
  frame format and the golden vectors are format: a decoder must keep decoding
  every payload ever written, and decoding must be deterministic - the same
  payload yields the same bytes on every backend and platform. This does NOT
  freeze the encoder's output: optimisation and ratio work deliberately change
  what the encoder emits (that is a new payload in the same format), which is
  the whole point of zone B. What no branch may do is change the meaning of an
  existing codec id/version - no field reordering, no new required bits - 
  without an ADR and a new codec id or params version.

## 2. Zone A: CUDA-first (this machine)

Owner: the CUDA branch. Goal: DGLZ2 fully accelerated on NVIDIA GPUs.

- `src/cuda/**`, `include/digamma/cuda/**`, `tests/unit/cuda/**` - device and
  buffer helpers, rANS/LIT kernels, checksum kernel, the resource backend, and
  their unit tests (see [ARCHITECTURE.md](ARCHITECTURE.md) §Extension points,
  "CUDA branch").
- The context rANS/LIT seam: `include/digamma/codec/dglz2/backend.hpp` - A
  defines the interface (`DecodeJob`, `EncodeJob`, `ContextModel`, ...) and the
  GPU adapter that implements it. A owns the signatures.
- `src/core/accel.cpp` (backend selection) and the CUDA-specific build parts:
  `cmake/DigammaCudaSupport.cmake`, `src/cuda/CMakeLists.txt`.
- CUDA documentation: A prepares the GPU/architecture sections and the CUDA
  entries of `CHANGELOG.md`; the actual edit of `CHANGELOG.md` is a shared-file
  change (§4), so it lands with a single named owner.

## 3. Zone B: CPU/AMD and compression optimisation (other machine)

Owner: the CPU branch. Goal: a fast, portable CPU path (including AMD) and
better ratio per data type.

- CPU internals: `src/codec/{lz,rans,dglz,dglz2}/**` and
  `include/digamma/codec/{lz,rans,dglz,dglz2}/**` - except the seam header in
  §2, which is A's.
- The CPU backend behind A's seam, and future HIP adapters: B implements the
  interface without changing it (see §5, "Seam contract").
- `src/hip/**` (planned, not in the tree), `cmake/DigammaHipSupport.cmake`
  (planned), the `DIGAMMA_WITH_HIP` option (planned).
- `tests/unit/codec/**`, `tests/roundtrip/**` (CPU test sets).
- The media wrapper: `src/codec/media/**`, `include/digamma/codec/media/**`,
  `tests/unit/codec/media/**`, `docs/MEDIA.md` and the `media_payload` fuzz
  target.
- `bench/**`, `docs/DATA-TYPES.md`, and the algorithmic sections of
  `docs/DGLZ.md`, `docs/DGLZ2.md`, `docs/LZ.md`, `docs/RANS.md`.
- Ratio work driven by data type: model heuristics, the parser, the match
  finder, context modelling.

## 4. Shared and frozen

Change these only by agreement, with a single owner named for the PR:

- **Wire format**: codec id, payload layout, the 24-byte params, frame format
  and the golden vectors (`docs/FORMAT.md`, the format section of
  `docs/DGLZ2.md`, golden test files such as
  `tests/unit/codec/rans/golden_test.cpp` and `tests/unit/format/golden_test.cpp`).
  A golden file that happens to live inside a zone is still frozen: its
  expected bytes are format, not code. Any change needs a new codec id or
  params version, an ADR, and both sides agreeing.
- **Public API**: `include/digamma/codec/dglz.hpp` (umbrella),
  `include/digamma/codec/stream.hpp` plus `src/codec/stream/**`,
  `include/digamma/status.hpp`.
- **Root build**: `CMakeLists.txt`, `cmake/**` (other than the Cuda/Hip modules
  in §2/§3), `tests/CMakeLists.txt`, `tests/unit/CMakeLists.txt`,
  `src/codec/CMakeLists.txt`.
- **Global docs and consumers**: `docs/EMBEDDING.md`, `README.md`,
  `CHANGELOG.md`, `CONTRIBUTING.md`, `tests/consumer/**`. A zone may prepare
  content for these files (§2/§3), but the edit itself is a shared change with
  one owner per PR.

For each shared change, the PR names its temporary owner. Once merged, the file
is frozen again.

## 5. Merge protocol

- **Rebase often.** Each branch rebases on `origin/master` regularly; long-lived
  divergence is not welcome.
- **One PR = one logical change in one zone.** Touching another zone's files
  requires review from that zone's owner.
- **Seam contract.** A owns the interface in
  `include/digamma/codec/dglz2/backend.hpp`; B implements adapters behind it
  without changing the signatures. The CPU backend is the reference: for the
  same job an accelerated backend must produce the same bytes and the same
  statuses, and a backend that cannot take a job returns `kDeclined` so the
  codec redoes the block on the CPU. A breaking seam change needs an ADR and a
  `CHANGELOG.md` entry.
- **Build isolation.** CUDA is optional; a future HIP backend (planned) would
  be optional and independent of it (both may be OFF). A CPU build depends on
  neither.
- **Tests.** A is responsible for the CUDA test set, B for the CPU test set.
  CI does not split them into an A/B matrix: the three jobs (Windows/MSVC,
  CUDA compile-only, best-effort Linux) each run the same CTest suite.
- **Merge order.** Land shared/frozen changes first, then the zone changes that
  build on them.
- **Frozen-file conflicts** are resolved by whoever made the shared change,
  with the other side taking part.

## 6. Current baseline

At the time of writing, `origin/master` is `a2a12da`. Both branches start from
it. The hash drifts with every merge: re-check it (`git rev-parse origin/master`)
when merging - this document does not track later commits.

## 7. Checklist before a PR

- [ ] I did not touch another zone's files (or I have the owner's review).
- [ ] I did not change the wire format without an ADR and a new codec id or
      params version.
- [ ] I did not change the seam interface in
      `include/digamma/codec/dglz2/backend.hpp`.
- [ ] I updated the `[Unreleased]` section of `CHANGELOG.md`.
- [ ] I ran my side's test matrix (CUDA set for A, CPU set for B).
