# 0005 MIT license and dependency policy

- Status: Accepted
- Date: 2026-12-20

## Context

Digamma is an open-source archiver whose core is a format implementation and a
compression codec. Long-lived format tools are embedded into other products, so
the license and every dependency decision have downstream consequences. At the
same time a compression codec is exactly the kind of code where copied,
differently licensed snippets and opaque third-party kernels cause trouble
later.

Today the project has **no third-party dependencies**: the test harness, the
argument parser, the format layer, the LZ layer and the rANS layer are all
written in this repository. The benchmark harness uses the Python standard
library only, and optional external tools (`gzip`, `zstd`) are merely
invoked as separate processes, never linked.

## Decision

* The project is licensed under **MIT** (`LICENSE`).
* Dependencies are the exception, not the default. Prefer the C++ standard
  library and code already in the repository.
* A new dependency is allowed only when it is necessary, permissively licensed,
  recorded in `THIRD_PARTY_NOTICES.md` with its license text, and justified in
  a pull request (and in an ADR when it is architecture-level).
* No proprietary, source-available-only or copyleft-incompatible code may enter
  the core. This includes **proprietary GPU kernels**: CUDA kernels in
  `src/cuda` must be original or permissively licensed, not copied from a
  closed SDK.
* The CUDA toolkit is an **optional build dependency** selected by
  `DIGAMMA_WITH_CUDA`; it is governed by NVIDIA's own license, is never
  vendored, and the CPU build must stay fully functional without it.
* Tools that are only executed by the benchmark (`gzip`, `zstd`) are not
  dependencies of the product and are not listed as such; their absence is a
  skipped measurement, not an error.

## Consequences

* Anyone can embed `dgm` in a product under the MIT terms, including a
  proprietary one, as long as the copyright notice is kept.
* Vendoring code requires updating the notices and is visible in review.
* The GPU backend cannot be a thin wrapper around a closed-source kernel
  library; that rules out some shortcuts, by design.
* Contributors must be able to state the origin and license of every file they
  add.

## Errata

* 2026-12-21: the list of optional external tools in Context and Decision was
  updated when one benchmark adapter was removed. The decision itself
  (externally executed tools are not dependencies) is unchanged.
