# Third-party notices

Digamma itself is licensed under the MIT license, see [LICENSE](LICENSE).

## Policy

- The default is no dependency: the standard library and code already in this
  repository come first.
- A third-party component is listed here only when it is actually incorporated
  (source, headers, binaries or assets distributed with the project), together
  with its version, license and the full license text.
- Optional tools that are merely executed (the benchmark's `gzip`, `zstd`,
  `7z`) are not incorporated and are not listed.
- The CUDA toolkit is an optional build dependency (`DIGAMMA_WITH_CUDA=ON`) and
  is governed by NVIDIA's license; it is never vendored or distributed with
  Digamma.
- See [ADR 0005](docs/adr/0005-mit-license-and-dependencies.md) for the
  reasoning.

## Current third-party components

None.

Everything in this repository is original: the test harness (`tests/support`),
the CLI argument parser, the `.v6` format layer, the LZ layer and the rANS
entropy coder. The benchmark harness uses the Python standard library only.

When a component is added, append a section here with its name, version,
upstream URL, license and the license text.
