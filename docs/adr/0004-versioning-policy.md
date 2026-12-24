# 0004 Versioning policy

- Status: Accepted
- Date: 2026-12-20

## Context

The `.v6` format will keep evolving after the first release: new optional
fields, new checksum algorithms, new codecs, eventually an incompatible
redesign. A single version number cannot express both "this is a different
generation of the format" and "this archive uses one newer feature", and
readers must never silently misread an archive they do not fully understand.

## Decision

Two version fields with different jobs (`docs/FORMAT.md` §2.1):

* `format_version` (plus the trailing `06` of the magic) identifies the
  **format family / generation**. It changes only on an incompatible redesign,
  not for additive evolution. v1 is `6`.
* `min_reader_version` is the **minimum reader revision this archive actually
  needs**, derived from the features the writer used. A v1 archive that uses no
  newer capability carries `6`; the writer emits the minimum, never the
  reader capability it happens to be built with.
* A reader accepts an archive when `format_version == 6` (the family it
  implements) **and** `min_reader_version <= reader capability` (currently 6).
* Additive evolution is governed by flags and registries: required flag bits
  are hard errors, optional bits are ignored; unknown TOC `pid >= 0x8000` is a
  hard error while `pid < 0x8000` is skipped; codec ids are never reused. In
  v1 the tail is closed (only TOC, BLKX and PATHX between the block region and
  the Footer) and nothing follows the Footer.
* Codec versions are separate from the container revision: `codec_id`
  identifies the codec, and its parameter block carries its own version
  (DGLZ params v1 for `0x10`, DGLZ2 params v2 for `0x11`). A codec evolves
  inside the same container family without changing `format_version`.

## Consequences

* Old readers reject only archives that really need a newer reader, instead of
  rejecting every archive written by a newer tool.
* New readers keep accepting old archives, so the format stays backwards
  compatible inside a family.
* Writers must compute the minimum honestly; a feature that silently requires
  a newer reader without raising `min_reader_version` is a bug.
* Tests pin both fields (golden archives, negative tests) so the policy cannot
  drift unnoticed.
* A future incompatible redesign starts a new family (a new magic/version) and
  a new specification document instead of overloading these fields.

## Errata

- 2026-12-23: DGLZ2 parameter blocks are now version 3 (version 2 is still
  accepted when decoding); the decision - codec versions evolve separately
  from the container revision - is unchanged.
