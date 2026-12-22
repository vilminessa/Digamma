#!/usr/bin/env python3
"""Performance gate for codec changes, built on bench/stats.py.

The gate never changes machine settings: it records the environment, runs the
benchmark executables it is given, and judges the numbers against the
acceptance profile agreed with zone A (see bench/PERF-PROTOCOL.md).

Commands
--------

``env``
    Print (and optionally save) the environment snapshot: OS, CPU, power plan,
    Defender real-time state and git HEAD.

``compare BASE.json CAND.json``
    Unpaired comparison of two digamma_codec_bench JSON documents. A case is a
    blocking regression when the 95% bootstrap CI of the candidate median lies
    entirely above the baseline median by more than the combined MDE. A gain
    is accepted when it reaches the profile's minimum gain while the MDE stays
    inside the profile's budget.

``aa FIRST.json SECOND.json``
    A/A control of two documents: for every case the relative difference of
    the medians must stay below the case MDE (or ``--budget``). An A/A that is
    not below the MDE means the machine cannot resolve the target effect.

``ab --a EXE --b EXE``
    Interleaved A/B (or A/A with ``--aa``): the two executables run alternately,
    the order flips every round, and per-round medians are paired by round.
    Pairing cancels slow drift (frequency, background load) that an unpaired
    comparison mistakes for an effect. ``--json`` saves the verdict.

``ratio --log FILE``
    DGLZ2-vs-DGLZ1 ratio gate: parses the ``[ratio]`` lines of the DGLZ2 unit
    test report and requires the shipped auto configuration to be no worse
    than DGLZ1 max by more than 0.1% on every corpus. ``--check-max`` also
    checks the forced-max preset, ``--aggregate`` compares summed sizes.

Exit codes: 0 pass, 1 gate failure, 2 usage or input error.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import platform
import shutil
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import stats  # noqa: E402  (same directory, after sys.path setup)

MICRO = {"kind": "micro", "min_gain": 0.03, "max_mde": 0.015}
END_TO_END = {"kind": "end-to-end", "min_gain": 0.05, "max_mde": 0.025}
RATIO_TOLERANCE = 0.001  # DGLZ2 may be 0.1% worse than DGLZ1 max


# --- input handling --------------------------------------------------------


def read_text(path: str | Path) -> str:
    """Reads a text artifact, tolerating the UTF-16 a PowerShell redirect writes."""
    data = Path(path).read_bytes()
    if data.startswith(b"\xff\xfe") or data.startswith(b"\xfe\xff"):
        return data.decode("utf-16")
    return data.decode("utf-8-sig", "replace")


def load_cases(path: str | Path) -> dict[str, dict]:
    """Maps case name -> case object from a codec bench JSON document."""
    document = json.loads(read_text(path))
    cases = document["cases"] if isinstance(document, dict) else document
    return {case["name"]: case for case in cases}


def case_samples(case: dict) -> list[float]:
    return [float(value) for value in case["samples_ns"]]


def profile_of(kind: str | None, min_gain: float | None, max_mde: float | None) -> dict:
    if kind == "end-to-end":
        profile = dict(END_TO_END)
    elif kind == "micro" or kind is None:
        profile = dict(MICRO)
    else:
        raise SystemExit(f"unknown kind '{kind}'")
    if min_gain is not None:
        profile["min_gain"] = float(min_gain)
    if max_mde is not None:
        profile["max_mde"] = float(max_mde)
    return profile


# --- gate logic ------------------------------------------------------------


def _outlier_count(values: list[float]) -> int:
    return sum(1 for flag in stats.flag_outliers(values) if flag)


def evaluate_unpaired(
    baseline: dict[str, dict],
    candidate: dict[str, dict],
    profile: dict | None = None,
    require_gain: bool = False,
) -> dict:
    """Unpaired comparison of two loaded case maps (lower ns is better)."""
    profile = profile or MICRO
    rows = []
    for name in sorted(set(baseline) & set(candidate)):
        a = case_samples(baseline[name])
        b = case_samples(candidate[name])
        if not a or not b:
            continue
        median_a = stats.median(a)
        median_b = stats.median(b)
        mde = math.hypot(stats.minimum_detectable_effect(a), stats.minimum_detectable_effect(b))
        ci_lo, ci_hi = stats.bootstrap_ci_median(b)
        gain = (median_a - median_b) / median_a if median_a else float("nan")
        # A regression is only blocking when the whole CI is above the
        # baseline by more than the MDE (the protocol's "+MDE" rule).
        regression = bool(median_a and ci_lo > median_a * (1.0 + mde))
        improvement = bool(
            median_a
            and gain >= profile["min_gain"]
            and mde <= profile["max_mde"]
            and ci_hi < median_a
        )
        rows.append(
            {
                "name": name,
                "baseline_ns": median_a,
                "candidate_ns": median_b,
                "gain": gain,
                "mde": mde,
                "ci_lo_ns": ci_lo,
                "ci_hi_ns": ci_hi,
                "regression": regression,
                "improvement": improvement,
                "outliers": _outlier_count(b),
            }
        )
    blocked = any(row["regression"] for row in rows)
    accepted = [row["name"] for row in rows if row["improvement"]]
    return {
        "mode": "compare",
        "profile": profile,
        "rows": rows,
        "blocked": blocked,
        "accepted": accepted,
        "missing": sorted(set(baseline) ^ set(candidate)),
        "ok": not blocked and (bool(accepted) or not require_gain),
    }


def evaluate_aa(
    first: dict[str, dict],
    second: dict[str, dict],
    budget: float | None = None,
) -> dict:
    """A/A control: the two runs must not differ by more than the MDE."""
    rows = []
    for name in sorted(set(first) & set(second)):
        a = case_samples(first[name])
        b = case_samples(second[name])
        if not a or not b:
            continue
        noise = stats.aa_noise(a, b)
        limit = budget if budget is not None else noise["mde_rel"]
        rows.append(
            {
                "name": name,
                "rel_diff": noise["rel_diff"],
                "mde_rel": noise["mde_rel"],
                "limit": limit,
                "pass": bool(noise["rel_diff"] <= limit),
                "outliers": _outlier_count(b),
            }
        )
    failed = [row["name"] for row in rows if not row["pass"]]
    return {"mode": "aa", "budget": budget, "rows": rows, "failed": failed, "ok": not failed}


def round_medians(document: dict[str, dict]) -> dict[str, float]:
    return {name: stats.median(case_samples(case)) for name, case in document.items()}


def evaluate_paired(
    rounds_a: list[dict[str, float]],
    rounds_b: list[dict[str, float]],
    profile: dict | None = None,
    require_gain: bool = False,
    aa_budget: float | None = None,
    aa_mode: bool = False,
) -> dict:
    """Paired A/B (or A/A) over per-round medians.

    ``ratio = b / a`` is relative time: above 1 means the candidate is slower.
    Pairing by round cancels the slow drift both sides see.
    """
    profile = profile or MICRO
    names = sorted(set(rounds_a[0]) & set(rounds_b[0])) if rounds_a and rounds_b else []
    rows = []
    for name in names:
        ratios = [
            b[name] / a[name]
            for a, b in zip(rounds_a, rounds_b)
            if a.get(name) and b.get(name)
        ]
        if len(ratios) < 3:
            continue
        center = stats.median(ratios)
        mde = stats.minimum_detectable_effect(ratios)
        ci_lo, ci_hi = stats.bootstrap_ci_median(ratios)
        gain = 1.0 - center
        regression = bool(ci_lo > 1.0 + mde)
        improvement = bool(gain >= profile["min_gain"] and mde <= profile["max_mde"] and ci_hi < 1.0)
        if aa_budget is not None:
            aa_pass = abs(center - 1.0) <= aa_budget
        else:
            aa_pass = abs(center - 1.0) <= mde
        rows.append(
            {
                "name": name,
                "ratios": ratios,
                "median_ratio": center,
                "mde": mde,
                "ci_lo": ci_lo,
                "ci_hi": ci_hi,
                "gain": gain,
                "regression": regression,
                "improvement": improvement,
                "aa_pass": aa_pass,
                "outliers": _outlier_count(ratios),
            }
        )
    blocked = any(row["regression"] for row in rows)
    accepted = [row["name"] for row in rows if row["improvement"]]
    aa_failed = [row["name"] for row in rows if not row["aa_pass"]]
    ok = not blocked and (bool(accepted) or not require_gain)
    if aa_mode or aa_budget is not None:
        ok = ok and not aa_failed
    return {
        "mode": "paired",
        "profile": profile,
        "rounds": len(rounds_a),
        "rows": rows,
        "blocked": blocked,
        "accepted": accepted,
        "aa_failed": aa_failed,
        "ok": ok,
    }


# --- running the executables ----------------------------------------------


def run_bench(
    executable: str,
    json_path: Path,
    runs: int,
    filter_text: str | None,
    timeout: float,
) -> None:
    environment = dict(os.environ)
    environment["DIGAMMA_BENCH_JSON"] = str(json_path)
    environment["DIGAMMA_BENCH_RUNS"] = str(runs)
    if filter_text:
        environment["DIGAMMA_BENCH_FILTER"] = filter_text
    else:
        environment.pop("DIGAMMA_BENCH_FILTER", None)
    completed = subprocess.run(
        [executable], capture_output=True, timeout=timeout, env=environment
    )
    if completed.returncode != 0:
        stderr = completed.stderr.decode("utf-8", "replace").strip()
        raise SystemExit(
            f"benchmark '{executable}' failed with {completed.returncode}: {stderr}"
        )


def interleave(args: argparse.Namespace) -> dict:
    out_dir = Path(args.out)
    out_dir.mkdir(parents=True, exist_ok=True)
    rounds_a: list[dict[str, float]] = []
    rounds_b: list[dict[str, float]] = []
    for round_index in range(args.rounds):
        order = ("a", "b") if round_index % 2 == 0 else ("b", "a")
        for side in order:
            executable = args.a if side == "a" else (args.a if args.aa else args.b)
            target = out_dir / f"round{round_index:02d}_{side}.json"
            run_bench(executable, target, args.runs, args.filter, args.timeout)
            document = load_cases(target)
            (rounds_a if side == "a" else rounds_b).append(round_medians(document))
    profile = profile_of(args.kind, args.min_gain, args.max_mde)
    return evaluate_paired(
        rounds_a,
        rounds_b,
        profile=profile,
        require_gain=args.require_gain,
        aa_budget=(args.budget if args.aa else None),
        aa_mode=args.aa,
    )


# --- environment snapshot --------------------------------------------------


def _run_text(argv: list[str], timeout: float = 10.0) -> str | None:
    try:
        completed = subprocess.run(argv, capture_output=True, timeout=timeout)
    except (OSError, subprocess.TimeoutExpired):
        return None
    text = completed.stdout.decode("utf-8", "replace").strip()
    if not text:
        text = completed.stderr.decode("utf-8", "replace").strip()
    return text or None


def cpu_name() -> str | None:
    if os.name == "nt":
        try:
            import winreg

            with winreg.OpenKey(
                winreg.HKEY_LOCAL_MACHINE,
                r"HARDWARE\DESCRIPTION\System\CentralProcessor\0",
            ) as key:
                name, _ = winreg.QueryValueEx(key, "ProcessorNameString")
                return str(name).strip()
        except OSError:
            return None
    return platform.processor() or None


def power_plan() -> str | None:
    if os.name != "nt":
        return None
    return _run_text(["powercfg", "/getactivescheme"])


def defender_realtime() -> str:
    if os.name != "nt":
        return "unknown"
    try:
        import winreg

        with winreg.OpenKey(
            winreg.HKEY_LOCAL_MACHINE,
            r"SOFTWARE\Microsoft\Windows Defender\Real-Time Protection",
        ) as key:
            disabled, _ = winreg.QueryValueEx(key, "DisableRealtimeMonitoring")
            return "disabled" if disabled else "enabled"
    except OSError:
        return "unknown"


def git_info() -> dict:
    sha = _run_text(["git", "rev-parse", "--short", "HEAD"], timeout=15)
    dirty = _run_text(["git", "status", "--porcelain"], timeout=15)
    return {"sha": sha, "dirty": bool(dirty)}


def environment_snapshot() -> dict:
    return {
        "os": f"{platform.system()} {platform.release()} ({platform.version()})",
        "cpu": cpu_name(),
        "host": platform.node(),
        "python": platform.python_version(),
        "power_plan": power_plan(),
        "defender": defender_realtime(),
        "git": git_info(),
    }


# --- ratio gate ------------------------------------------------------------


def parse_ratio_log(text: str) -> list[dict]:
    rows: list[dict] = []
    for line in text.splitlines():
        parts = line.split()
        if len(parts) < 6 or parts[0] != "[ratio]" or parts[1] == "corpus":
            continue
        try:
            dglz1_max = int(parts[2])
            dglz2_max = int(parts[3])
            dglz2_auto = int(parts[4])
        except ValueError:
            continue
        rows.append(
            {
                "corpus": parts[1],
                "dglz1_max": dglz1_max,
                "dglz2_max": dglz2_max,
                "dglz2_auto": dglz2_auto,
            }
        )
    return rows


def evaluate_ratio(
    rows: list[dict],
    tolerance: float = RATIO_TOLERANCE,
    corpora: list[str] | None = None,
    aggregate: bool = False,
    check_max: bool = False,
) -> dict:
    """DGLZ2 vs DGLZ1 max ratio gate.

    By default only the auto configuration (what users get) is checked, per
    corpus. ``check_max`` also requires the forced-max preset to stay within
    tolerance; ``aggregate`` compares the summed compressed sizes instead of
    each corpus. ``corpora`` restricts the check to named corpora.
    """
    selected = [row for row in rows if not corpora or row["corpus"] in corpora]
    if aggregate:
        dglz1 = sum(row["dglz1_max"] for row in selected)
        dglz2_max = sum(row["dglz2_max"] for row in selected)
        dglz2_auto = sum(row["dglz2_auto"] for row in selected)
        selected = [
            {"corpus": "aggregate", "dglz1_max": dglz1, "dglz2_max": dglz2_max, "dglz2_auto": dglz2_auto}
        ]
    checked = []
    for row in selected:
        baseline = row["dglz1_max"]
        if baseline <= 0:
            continue
        max_rel = row["dglz2_max"] / baseline - 1.0
        auto_rel = row["dglz2_auto"] / baseline - 1.0
        checked.append(
            {
                **row,
                "max_rel": max_rel,
                "auto_rel": auto_rel,
                "max_ok": max_rel <= tolerance,
                "auto_ok": auto_rel <= tolerance,
            }
        )
    failed = [
        row["corpus"]
        for row in checked
        if not row["auto_ok"] or (check_max and not row["max_ok"])
    ]
    return {
        "mode": "ratio",
        "tolerance": tolerance,
        "aggregate": aggregate,
        "check_max": check_max,
        "rows": checked,
        "failed": failed,
        "ok": not failed,
    }


# --- command line ----------------------------------------------------------


def print_human(verdict: dict) -> None:
    mode = verdict["mode"]
    if mode == "ratio":
        print(f"{'corpus':<16} {'v1 max':>10} {'v2 max':>10} {'v2 auto':>10} {'max rel':>9} {'auto rel':>9}")
        for row in verdict["rows"]:
            print(
                f"{row['corpus']:<16} {row['dglz1_max']:>10} {row['dglz2_max']:>10} "
                f"{row['dglz2_auto']:>10} {row['max_rel']:>+8.2%} {row['auto_rel']:>+8.2%}"
            )
    elif mode == "aa":
        for row in verdict["rows"]:
            print(
                f"{'PASS' if row['pass'] else 'FAIL'} {row['name']:<32} "
                f"rel {row['rel_diff']:.4f}  mde {row['mde_rel']:.4f}  limit {row['limit']:.4f}"
            )
    else:
        profile = verdict["profile"]
        print(
            f"{profile['kind']}: min gain {profile['min_gain']:.2%}, "
            f"MDE budget {profile['max_mde']:.2%}"
        )
        for row in verdict["rows"]:
            label = "BLOCK" if row["regression"] else ("GAIN " if row["improvement"] else "ok   ")
            if "median_ratio" in row:
                ratio = row["median_ratio"]
            elif row.get("candidate_ns"):
                ratio = row["baseline_ns"] / row["candidate_ns"]
            else:
                ratio = float("nan")
            print(
                f"{label} {row['name']:<32} gain {row['gain']:>+8.2%}  "
                f"mde {row['mde']:.4f}  ratio {ratio:.4f}  outliers {row['outliers']}"
            )
        if verdict.get("aa_failed"):
            print(f"A/A above MDE: {', '.join(verdict['aa_failed'])}")
    print(f"verdict: {'PASS' if verdict['ok'] else 'FAIL'}")


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)

    env = sub.add_parser("env", help="record the measurement environment")
    env.add_argument("--json", help="write the snapshot to this file")

    compare = sub.add_parser("compare", help="unpaired comparison of two bench JSONs")
    compare.add_argument("baseline")
    compare.add_argument("candidate")
    compare.add_argument("--kind", choices=["micro", "end-to-end"], default="micro")
    compare.add_argument("--min-gain", type=float)
    compare.add_argument("--max-mde", type=float)
    compare.add_argument("--require-gain", action="store_true")
    compare.add_argument("--json", help="write the verdict to this file")

    aa = sub.add_parser("aa", help="A/A control of two bench JSONs")
    aa.add_argument("first")
    aa.add_argument("second")
    aa.add_argument("--budget", type=float, help="fixed relative budget instead of the case MDE")

    ab = sub.add_parser("ab", help="interleaved A/B (or A/A with --aa) over the executables")
    ab.add_argument("--a", required=True)
    ab.add_argument("--b")
    ab.add_argument("--aa", action="store_true", help="run --a as both sides (A/A)")
    ab.add_argument("--rounds", type=int, default=12)
    ab.add_argument("--runs", type=int, default=5)
    ab.add_argument("--filter")
    ab.add_argument("--out", default="bench/results/perf_gate")
    ab.add_argument("--timeout", type=float, default=600.0)
    ab.add_argument("--kind", choices=["micro", "end-to-end"], default="micro")
    ab.add_argument("--min-gain", type=float)
    ab.add_argument("--max-mde", type=float)
    ab.add_argument("--budget", type=float, help="fixed relative budget for the A/A control")
    ab.add_argument("--require-gain", action="store_true")
    ab.add_argument("--json", help="write the verdict to this file")

    ratio = sub.add_parser("ratio", help="DGLZ2 vs DGLZ1 max ratio gate from a test log")
    ratio.add_argument("--log", required=True)
    ratio.add_argument("--tolerance", type=float, default=RATIO_TOLERANCE)
    ratio.add_argument("--corpora", help="comma-separated corpus names to check")
    ratio.add_argument("--aggregate", action="store_true", help="compare summed sizes, not each corpus")
    ratio.add_argument("--check-max", action="store_true", help="also check the forced-max preset")
    ratio.add_argument("--json", help="write the verdict to this file")

    return parser


def save_json(path: str | None, document: dict) -> None:
    if not path:
        return
    target = Path(path)
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8")


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    if args.command == "env":
        document = environment_snapshot()
        save_json(args.json, document)
        print(json.dumps(document, indent=2))
        return 0
    if args.command == "compare":
        verdict = evaluate_unpaired(
            load_cases(args.baseline),
            load_cases(args.candidate),
            profile=profile_of(args.kind, args.min_gain, args.max_mde),
            require_gain=args.require_gain,
        )
    elif args.command == "aa":
        verdict = evaluate_aa(load_cases(args.first), load_cases(args.second), args.budget)
    elif args.command == "ab":
        if not args.aa and not args.b:
            raise SystemExit("ab needs --b unless --aa is set")
        verdict = interleave(args)
    elif args.command == "ratio":
        rows = parse_ratio_log(read_text(args.log))
        if not rows:
            print("ratio: no [ratio] lines found", file=sys.stderr)
            return 2
        corpora = [item.strip() for item in args.corpora.split(",")] if args.corpora else None
        verdict = evaluate_ratio(
            rows,
            tolerance=args.tolerance,
            corpora=corpora,
            aggregate=args.aggregate,
            check_max=args.check_max,
        )
    else:  # pragma: no cover - argparse enforces the choices
        raise SystemExit(f"unknown command '{args.command}'")
    print_human(verdict)
    save_json(getattr(args, "json", None), verdict)
    return 0 if verdict["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
