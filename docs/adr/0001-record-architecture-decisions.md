# 0001 Record architecture decisions

- Status: Accepted
- Date: 2026-12-20

## Context

Digamma is a long-lived format project: the `.v6` container, the DGLZ codec and
the public CLI contract outlive any single contributor. Decisions about them
were previously scattered across commit messages, code comments and the format
specification, which makes it hard to tell *what* was decided, *why*, and
whether an old choice is still in force.

The project needs a lightweight, reviewable record that survives rewrites of
the code and of the prose documentation.

## Decision

Architecture decisions are recorded as ADRs in `docs/adr/`, using this format:

* One file per decision: `NNNN-short-kebab-case-title.md`, numbered
  sequentially, never renumbered.
* Every ADR has the sections **Status**, **Context**, **Decision** and
  **Consequences**, in that order. Status is one of `Proposed`, `Accepted`,
  `Superseded by NNNN` or `Deprecated`.
* ADRs are written in English, like `docs/FORMAT.md`.
* An accepted ADR is immutable. A changed decision gets a new ADR that
  supersedes the old one; the old file is only updated in its Status line.
* ADRs record decisions, not implementation detail. Normative format and codec
  rules stay in `docs/FORMAT.md` and `docs/DGLZ.md`; the ADR explains the
  reasoning and the trade-offs behind them.
* A pull request that changes an architecture-level choice (layering, format
  policy, codec choice, dependency policy) adds an ADR or points to an
  existing one.

## Consequences

* The reasoning behind the format and the codec is reviewable without reading
  the history.
* Reviewers can reject a change by disagreeing with its ADR before code is
  written.
* Small overhead per architecture-level change (one extra file), which is
  deliberately not required for ordinary fixes.

## Errata

- 2026-12-21: Clarification of the immutability rule. The Decision text of an
  accepted ADR is never edited, but a dated **Errata** section may be appended
  to record factual corrections that do not change the decision (a wrong
  path, count or description of the implementation). Errata never restate or
  soften a decision: a changed decision still needs a new ADR that supersedes
  the old one, and only then does the old Status line change.
