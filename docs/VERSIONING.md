# Versioning

This document defines how Digamma versions are assigned. It is a policy, not a
changelog.

## Source of truth

- The product/package version is `project(Digamma VERSION X.Y.Z)` in
  `CMakeLists.txt`. This is the only canonical version number.
- CMake generates `digamma/version.hpp` (`DIGAMMA_VERSION_*`,
  `DIGAMMA_VERSION_STRING`, `digamma::kVersion`) from it. The CLI, archive
  creator metadata, and the CMake package version all use that value.
- Release CI may override the version from a tag with
  `-DDIGAMMA_RELEASE_VERSION=vX.Y.Z` (or `vX.Y.Z-rc.1`). The numeric
  `MAJOR.MINOR.PATCH` part is used for CMake/package compatibility; the full
  string (including a prerelease suffix) is used as `DIGAMMA_VERSION_STRING`.

## Version axes (kept separate)

| Axis | Where | Rule |
| --- | --- | --- |
| Product SemVer | `CMakeLists.txt` / `digamma/version.hpp` | CLI, package, release artifacts, archive creator metadata. |
| Container format | `include/digamma/format/constants.hpp` (`format_version`, `min_reader_version`) | Changes only by the format compatibility rules (`docs/FORMAT.md` §16.2). Never derived from product SemVer. |
| Codec id | `docs/FORMAT.md` §11 / codec registry | Fixed meaning; never reused for a different codec. New meaning = new id. |
| Codec params/payload version | `dglz/params.hpp`, `dglz2/params.hpp`, `media/media.hpp` | Independent from product SemVer; decoders accept old versions, writers emit the newest safe default. |
| Codec API version | `DIGAMMA_CODEC_API_VERSION` (`version.hpp`) | Bumped only on incompatible codec API changes. |

`creator_version` stored in an archive identifies the tool that wrote it; it
does not affect readability.

## Pre-1.0 policy (`0.y.z`)

- `0.y.0` may contain incompatible API/CLI/behavior changes.
- `0.y.z` is for fixes and compatible additions.
- Old archives must remain readable. New format features must raise
  `min_reader_version` / use a new codec id or params version as required by
  `docs/FORMAT.md`.
- CMake package compatibility is `SameMinorVersion` (current CMake config).

## 1.0.0 gate (owner decision)

Cut `1.0.0` when the `.v6` format/min_reader policy is stable, the public
`Digamma::codec` API and `DIGAMMA_CODEC_API_VERSION` policy are fixed, the CLI
contract is declared stable, CI is green on supported platforms, and a
reproducible release artifact exists.

## Tags and artifacts

- Stable release tag: `vX.Y.Z` (GitHub Release).
- Beta/pre-release tag: `bX.Y.Z.N` (GitHub Pre-release, built from `dev-b`).
- Artifact name: `digamma-vX.Y.Z-windows-x64-msvc.zip` (plus target/toolchain
  suffixes when more targets are added).
