#!/usr/bin/env python3
"""Markdown report and Pareto data for the benchmark harness."""

from __future__ import annotations

import math

from results import PARETO_FIELDS


def _num(value, digits: int = 2) -> str:
    try:
        number = float(value)
    except (TypeError, ValueError):
        return str(value)
    if math.isnan(number):
        return "n/a"
    return f"{number:.{digits}f}"


def _ci(median_value, low, high, digits: int = 2) -> str:
    return f"{_num(median_value, digits)} [{_num(low, digits)}, {_num(high, digits)}]"


def markdown_table(headers: list[str], rows: list[list]) -> str:
    lines = ["| " + " | ".join(headers) + " |", "|" + "|".join("---" for _ in headers) + "|"]
    for row in rows:
        lines.append("| " + " | ".join(str(cell) for cell in row) + " |")
    return "\n".join(lines)


def pareto_rows(summary: list[dict]) -> list[dict]:
    """Ratio x speed points with a Pareto-front flag per corpus.

    The front maximises both the compression ratio and the compression speed:
    a point is dominated when another point is at least as good on both axes
    and strictly better on one.
    """
    rows: list[dict] = []
    by_corpus: dict[str, list[dict]] = {}
    for item in summary:
        by_corpus.setdefault(item["corpus"], []).append(item)
    for corpus, items in by_corpus.items():
        points = []
        for item in items:
            ratio = float(item["ratio_median"])
            speed = float(item["compress_mbps_median"])
            points.append((ratio, speed, item))
        for ratio, speed, item in points:
            dominated = any(
                other_ratio >= ratio
                and other_speed >= speed
                and (other_ratio > ratio or other_speed > speed)
                for other_ratio, other_speed, other in points
                if other is not item
            )
            rows.append(
                {
                    "tier": item["tier"],
                    "corpus": corpus,
                    "tool": item["tool"],
                    "config": item["config"],
                    "kind": "dgm" if item["tool"].startswith("dgm") else "external",
                    "ratio_median": _num(ratio, 4),
                    "compress_mbps_median": _num(speed, 2),
                    "decompress_mbps_median": _num(item["decompress_mbps_median"], 2),
                    "pareto_front": "yes" if not dominated else "no",
                }
            )
    rows.sort(key=lambda row: (row["corpus"], row["tool"]))
    return rows


def _environment_section(meta: dict) -> str:
    env = meta.get("environment", {})
    git = env.get("git", {})
    git_text = git.get("sha") or "unknown"
    if git.get("dirty"):
        git_text += " (dirty working tree)"
    lines = [
        "## Environment",
        "",
        markdown_table(
            ["Item", "Value"],
            [
                ["OS", env.get("os", "unknown")],
                ["CPU", env.get("cpu", "unknown")],
                ["Host", env.get("host", "unknown")],
                ["Python", env.get("python", "unknown")],
                ["dgm", f"`{meta.get('dgm', {}).get('path', '?')}` - {meta.get('dgm', {}).get('version') or 'unknown'}"],
                ["Build type", env.get("build_type") or "unknown"],
                ["Git", git_text],
                ["Power plan", env.get("power_plan") or "unknown"],
                ["Defender real-time", env.get("defender") or "unknown"],
                ["Tier", meta.get("tier", "?")],
                ["Generated", meta.get("started", "?")],
            ],
        ),
        "",
    ]
    tools = meta.get("tools", {})
    if tools:
        tool_rows = []
        for name, info in tools.items():
            state = info.get("version") or ("available" if info.get("available") else "skipped")
            if not info.get("available"):
                state = f"skipped ({info.get('reason', 'not available')})"
            tool_rows.append([name, state])
        lines += ["Tool versions:", "", markdown_table(["Tool", "Version"], tool_rows), ""]
    spawn = meta.get("spawn_overhead_s", {})
    if spawn:
        lines += [
            "Process spawn overhead (median of 20 launches): "
            + ", ".join(f"`{name}` {value * 1000:.1f} ms" for name, value in spawn.items()),
            "",
        ]
    return "\n".join(lines)


def build(meta: dict, summary: list[dict], validity: dict, noise_rows: list[dict] | None) -> str:
    lines = [
        "# Digamma benchmark report",
        "",
        f"Tier **{meta.get('tier', '?')}**, run `{meta.get('run_id', '?')}`. "
        "Ratio = original / compressed (higher is better), speeds in MB/s "
        "over the original size (1 MB = 10^6 bytes). Values are medians with "
        "a 95% bootstrap CI.",
        "",
        _environment_section(meta),
    ]

    corpora = []
    for item in summary:
        if item["corpus"] not in corpora:
            corpora.append(item["corpus"])
    for corpus in corpora:
        items = [item for item in summary if item["corpus"] == corpus]
        items.sort(key=lambda item: float(item["ratio_median"]), reverse=True)
        lines += [f"## Corpus `{corpus}`", ""]
        lines.append(
            markdown_table(
                ["Tool", "Config", "Ratio", "Compress MB/s", "Decompress MB/s", "n"],
                [
                    [
                        item["tool"],
                        item["config"],
                        _ci(item["ratio_median"], item["ratio_ci_lo"], item["ratio_ci_hi"], 3),
                        _ci(item["compress_mbps_median"], item["compress_mbps_ci_lo"], item["compress_mbps_ci_hi"]),
                        _ci(item["decompress_mbps_median"], item["decompress_mbps_ci_lo"], item["decompress_mbps_ci_hi"]),
                        item["n_rounds"],
                    ]
                    for item in items
                ],
            )
        )
        lines.append("")
        lines.append(
            markdown_table(
                ["Tool", "Config", "Peak RSS MiB", "MAD outliers"],
                [
                    [item["tool"], item["config"], _num(item["peak_rss_mib_median"], 1), item["outliers"]]
                    for item in items
                ],
            )
        )
        lines.append("")

    lines += [
        "## Pareto (ratio x speed)",
        "",
        "The full point set is written to `pareto.csv`; the front maximises "
        "ratio and compression speed at once.",
        "",
    ]
    pareto = pareto_rows(summary)
    if pareto:
        lines.append(
            markdown_table(
                ["Corpus", "Tool", "Ratio", "Compress MB/s", "Decompress MB/s", "Front"],
                [
                    [row["corpus"], row["tool"], row["ratio_median"], row["compress_mbps_median"],
                     row["decompress_mbps_median"], row["pareto_front"]]
                    for row in pareto
                ],
            )
        )
        lines.append("")

    lines += [
        "## Validity",
        "",
        markdown_table(
            ["Check", "Value"],
            [
                ["Trials recorded", validity.get("rows", 0)],
                ["ok", validity.get("ok", 0)],
                ["verify_fail", validity.get("verify_fail", 0)],
                ["error", validity.get("error", 0)],
                ["skipped rows", validity.get("skipped", 0)],
                ["Tools skipped", ", ".join(validity.get("skipped_tools", [])) or "none"],
                ["Corpora skipped", ", ".join(validity.get("skipped_corpora", [])) or "none"],
                ["Rounds (min / max)", f"{validity.get('runs', '?')} / {validity.get('max_runs', '?')}"],
                ["Target relative CI", _num(validity.get("target_rel_ci", 0), 3)],
            ],
        ),
        "",
        "* `verify_fail` and `error` rows stay in `raw.csv`, are excluded from "
        "the summary, and make the harness exit non-zero.",
        "* MAD outliers are flagged, never dropped.",
        "* Speeds are wall time of a fresh process per trial; spawn overhead "
        "is reported in the environment section.",
    ]
    rejections = validity.get("rejections") or []
    if rejections:
        lines += [
            "",
            "Rejected trials:",
            "",
            markdown_table(
                ["Corpus", "Tool", "Status", "Rows"],
                [[row["corpus"], row["tool"], row["status"], row["count"]] for row in rejections],
            ),
        ]
    if noise_rows:
        lines += [
            "",
            "### A/A noise floor",
            "",
            "Two series of the same command; the spread is pure run-to-run noise.",
            "",
            markdown_table(
                ["Corpus", "Tool", "Rel diff", "MDE (rel)"],
                [
                    [row["corpus"], row["tool"], _num(row["rel_diff"], 4), _num(row["mde_rel"], 4)]
                    for row in noise_rows
                ],
            ),
        ]
    lines.append("")
    return "\n".join(lines)
