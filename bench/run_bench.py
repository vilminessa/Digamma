#!/usr/bin/env python3
"""Digamma benchmark harness - the single entry point.

One raw CSV row is one trial: compress -> test -> decompress -> SHA-256 check,
for one corpus file, tool configuration and round. Summary aggregates are
always recomputed from raw.

Examples:
    python bench/run_bench.py --tier smoke --dgm build/agent-bench/bin/dgm.exe
    python bench/run_bench.py --tier quick --estimate
    python bench/run_bench.py --tier smoke --resume --noise
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import random
import shutil
import socket
import subprocess
import sys
import time
from datetime import datetime, timezone
from pathlib import Path

import gen_corpora
import memwatch
import report
import results
import stats
import timer
import tools as tools_mod

BENCH_DIR = Path(__file__).resolve().parent
REPO_ROOT = BENCH_DIR.parent
CORPUS_DIR = BENCH_DIR / "corpus"
RESULTS_ROOT = BENCH_DIR / "results"
TMP_DIR = BENCH_DIR / "tmp"
MATRIX_PATH = BENCH_DIR / "matrix.json"

NO_WINDOW = subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0
SHUFFLE_SEED = 0x0D6A


# --------------------------------------------------------------------------
# Small helpers
# --------------------------------------------------------------------------


def utc_now() -> datetime:
    return datetime.now(timezone.utc)


def iso(ts: datetime) -> str:
    return ts.strftime("%Y-%m-%dT%H:%M:%SZ")


def sha256_file(path: Path, chunk: int = 1 << 20) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(chunk), b""):
            digest.update(block)
    return digest.hexdigest()


def tree_hashes(root: Path) -> dict[str, str]:
    """Relative POSIX path -> SHA-256 for every file under *root*."""
    return {path.relative_to(root).as_posix(): sha256_file(path) for path in sorted(root.rglob("*")) if path.is_file()}


def mib(value) -> float:
    return 0.0 if value is None else value / (1024.0 * 1024.0)


def safe_name(text: str, limit: int = 48) -> str:
    cleaned = "".join(ch if ch.isalnum() or ch in "._-" else "_" for ch in text)
    digest = hashlib.sha1(text.encode("utf-8")).hexdigest()[:8]
    return f"{cleaned[:limit]}_{digest}"


def join_notes(*parts) -> str:
    return "; ".join(str(part) for part in parts if part)


def fmt_seconds(value: float) -> str:
    if value < 60:
        return f"{value:.1f}s"
    minutes, seconds = divmod(value, 60)
    if minutes < 60:
        return f"{int(minutes)}m {seconds:.0f}s"
    hours, minutes = divmod(minutes, 60)
    return f"{int(hours)}h {int(minutes)}m"


def load_matrix(path: Path = MATRIX_PATH) -> dict:
    with open(path, encoding="utf-8") as handle:
        return json.load(handle)


def resolve_dgm(spec: str) -> str:
    candidate = Path(spec)
    if candidate.is_file():
        return str(candidate.resolve())
    found = shutil.which(spec)
    return found or spec


def csv_list(text: str | None) -> list[str] | None:
    if not text:
        return None
    return [item.strip() for item in text.split(",") if item.strip()]


# --------------------------------------------------------------------------
# Process execution
# --------------------------------------------------------------------------


def run_process(argv: list[str], stdout_path: str | None = None, timeout: float = 600.0):
    """Run one process: (returncode, wall seconds, peak RSS bytes, stderr tail).

    The wall time covers CreateProcess through process exit, measured with the
    QPC-backed ``perf_counter``. Peak RSS is read from the process handle after
    the process has exited. A timeout returns ``(-1, ..., "timeout")``.
    """
    handle = None
    try:
        stdout = subprocess.DEVNULL
        if stdout_path is not None:
            handle = open(stdout_path, "wb")
            stdout = handle
        start = timer.now()
        process = subprocess.Popen(
            argv,
            stdin=subprocess.DEVNULL,
            stdout=stdout,
            stderr=subprocess.PIPE,
            creationflags=NO_WINDOW,
        )
        try:
            _, stderr = process.communicate(timeout=timeout)
            code = process.returncode
            note = ""
        except subprocess.TimeoutExpired:
            process.kill()
            _, stderr = process.communicate()
            code = -1
            note = f"timeout after {timeout:.0f}s"
        elapsed = timer.now() - start
        peak = memwatch.peak_rss_bytes(process)
        lines = (stderr or b"").decode("utf-8", "replace").strip().splitlines()
        tail = lines[-1][:200] if lines else ""
        return code, elapsed, peak, join_notes(note, tail)
    finally:
        if handle is not None:
            handle.close()


def corrupt_file(path: Path) -> bool:
    """Flip one byte in the middle of *path* (test-only fault injection)."""
    data = path.read_bytes()
    if not data:
        return False
    index = len(data) // 2
    path.write_bytes(data[:index] + bytes([data[index] ^ 0xFF]) + data[index + 1 :])
    return True


# --------------------------------------------------------------------------
# Trial runner
# --------------------------------------------------------------------------


class Runner:
    def __init__(
        self,
        *,
        tier_name: str,
        tier: dict,
        tools,
        spawn,
        manifest: dict,
        writer: results.RawWriter,
        rows: list[dict],
        existing: set[tuple],
        dgm: str,
        run_id: str,
        noise: bool,
        fault: str,
        retry_through: int,
        seed: int,
        verbose: bool,
    ) -> None:
        self.tier_name = tier_name
        self.tier = tier
        self.tools = tools
        self.spawn = spawn
        self.writer = writer
        self.rows = rows
        self.existing = existing
        self.dgm = dgm
        self.run_id = run_id
        self.noise = noise
        self.fault = fault
        self.fault_remaining = 0 if fault == "none" else 1
        self.retry_through = retry_through
        self.seed = seed
        self.verbose = verbose
        self.timeout = float(tier.get("timeout_s", 600))
        self.tmp_dir = TMP_DIR / run_id
        self.sha_by_file = {
            (entry["name"], record["path"]): record["sha256"]
            for entry in manifest["corpora"]
            for record in entry.get("files", [])
        }
        self.failures = 0

    # -- one trial ---------------------------------------------------------

    def _trial(self, combo, round_no: int, series: str, record: bool) -> tuple[dict, Path | None]:
        corpus, rel_file, tool = combo
        input_path = CORPUS_DIR / corpus / rel_file
        input_sha = self.sha_by_file[(corpus, rel_file)]
        original_bytes = input_path.stat().st_size
        work = self.tmp_dir / (
            safe_name(f"{corpus}/{rel_file}") + "__" + safe_name(tool.name) + f"__r{round_no}" + (f"_{series}" if series else "")
        )
        shutil.rmtree(work, ignore_errors=True)
        outdir = work / "out"
        outdir.mkdir(parents=True)
        archive = work / (input_path.name + tool.archive_suffix)
        out_file = outdir / input_path.name
        values = {
            "dgm": self.dgm,
            "input": str(input_path),
            "archive": str(archive),
            "outdir": str(outdir),
            "out": str(out_file),
            "level": tool.level,
        }
        row: dict = {
            "run_id": self.run_id,
            "timestamp": iso(utc_now()),
            "tier": self.tier_name,
            "corpus": corpus,
            "file": rel_file,
            "tool": tool.name,
            "config": tool.config,
            "round": round_no,
            "series": series,
            "status": "error",
            "notes": "",
            "orig_bytes": original_bytes,
            "input_sha256": input_sha,
            "spawn_overhead_s": f"{self.spawn.get(tools_mod.shared_executable(tool, self.dgm), 0.0):.6f}",
        }

        # 1. compress ------------------------------------------------------
        command = tool.argv("compress", values)
        if command is None:
            row["notes"] = "no compress template"
            return row, work
        argv, stdout_path = command
        if record and self.fault_remaining > 0 and self.fault == "compress-fail":
            self.fault_remaining -= 1
            argv = argv + ["--__bench_injected_bad_option__"]
            row["notes"] = join_notes(row.get("notes"), "injected fault: bad compress option")
        code, seconds, peak, note = run_process(argv, stdout_path, self.timeout)
        archived = archive.stat().st_size if archive.is_file() else 0
        if record and self.fault_remaining > 0 and self.fault == "corrupt-archive" and archived:
            if corrupt_file(archive):
                self.fault_remaining -= 1
                row["notes"] = join_notes(row.get("notes"), "injected fault: corrupted archive")
        row["compress_s"] = f"{seconds:.6f}"
        row["compress_peak_rss_mib"] = f"{mib(peak):.2f}"
        row["comp_bytes"] = archived
        row["ratio"] = f"{original_bytes / archived:.6f}" if archived else "0"
        row["compress_mbps"] = f"{original_bytes / 1e6 / seconds:.3f}" if seconds > 0 else "0"
        if code != 0 or archived == 0:
            row["status"] = "error"
            row["notes"] = join_notes(row.get("notes"), f"compress rc={code}", note)
            row["total_s"] = f"{seconds:.6f}"
            return row, work

        # 2. test gate -----------------------------------------------------
        test_seconds = 0.0
        command = tool.argv("test", values)
        if command is not None:
            argv, stdout_path = command
            code, test_seconds, _, note = run_process(argv, stdout_path, self.timeout)
            row["test_s"] = f"{test_seconds:.6f}"
            if code != 0:
                row["status"] = "verify_fail"
                row["notes"] = join_notes(row.get("notes"), f"test rc={code}", note)
                row["total_s"] = f"{seconds + test_seconds:.6f}"
                return row, work

        # 3. decompress + verify ------------------------------------------
        command = tool.argv("decompress", values)
        if command is None:
            row["status"] = "error"
            row["notes"] = join_notes(row.get("notes"), "no decompress template")
            return row, work
        argv, stdout_path = command
        code, seconds_d, peak_d, note_d = run_process(argv, stdout_path, self.timeout)
        row["decompress_s"] = f"{seconds_d:.6f}"
        row["decompress_peak_rss_mib"] = f"{mib(peak_d):.2f}"
        row["decompress_mbps"] = f"{original_bytes / 1e6 / seconds_d:.3f}" if seconds_d > 0 else "0"
        if record and self.fault_remaining > 0 and self.fault == "sha-mismatch":
            restored = sorted(path for path in outdir.rglob("*") if path.is_file())
            if restored and corrupt_file(restored[0]):
                self.fault_remaining -= 1
                row["notes"] = join_notes(row.get("notes"), "injected fault: corrupted restored file")

        start = timer.now()
        actual = tree_hashes(outdir)
        verify_seconds = timer.now() - start
        row["verify_s"] = f"{verify_seconds:.6f}"
        row["total_s"] = f"{seconds + test_seconds + seconds_d + verify_seconds:.6f}"

        expected = {input_path.name: input_sha}
        if code != 0:
            row["status"] = "verify_fail"
            row["notes"] = join_notes(row.get("notes"), f"decompress rc={code}", note_d)
        elif actual != expected:
            missing = sorted(set(expected) - set(actual))
            extra = sorted(set(actual) - set(expected))
            bad = sorted(name for name in set(actual) & set(expected) if actual[name] != expected[name])
            row["status"] = "verify_fail"
            row["notes"] = join_notes(
                row.get("notes"),
                f"sha256 mismatch (missing={missing}, extra={extra}, differing={bad})",
            )
        else:
            row["status"] = "ok"
        if row["status"] == "ok":
            shutil.rmtree(work, ignore_errors=True)
            return row, None
        return row, work

    # -- bookkeeping -------------------------------------------------------

    def _key(self, combo, round_no: int, series: str) -> tuple:
        corpus, rel_file, tool = combo
        return (self.tier_name, corpus, rel_file, tool.name, tool.config, str(round_no), series)

    def run(self, combo, round_no: int, series: str, record: bool) -> dict | None:
        key = self._key(combo, round_no, series)
        if record and key in self.existing:
            return None
        row, work = self._trial(combo, round_no, series, record)
        if row["status"] != "ok" and work is not None:
            row["notes"] = join_notes(row.get("notes"), f"artifacts={work}")
        if row["status"] in ("verify_fail", "error"):
            self.failures += 1
            print(
                f"[bench] {row['status']}: {row['corpus']}/{row['file']} {row['tool']} "
                f"round {round_no} - {row.get('notes', '')}",
                file=sys.stderr,
            )
        if record:
            self.writer.write(row)
            self.existing.add(key)
            self.rows.append(row)
            if self.verbose:
                series_label = f" series {series}" if series else ""
                print(
                    f"[bench] {row['status']:<11} {row['corpus']}/{row['file']} "
                    f"{row['tool']} round {round_no}{series_label}",
                    flush=True,
                )
        return row

    # -- rounds ------------------------------------------------------------

    def _order(self, combos, salt: int):
        order = list(combos)
        random.Random(self.seed + salt).shuffle(order)
        return order

    def _needs_more(self, min_runs: int, target: float) -> bool:
        aggregates = round_aggregates(self.rows, self.tier_name)
        groups: dict[tuple, list[float]] = {}
        for aggregate in aggregates:
            groups.setdefault((aggregate["corpus"], aggregate["tool"], aggregate["config"], aggregate["series"]), []).append(
                aggregate["ratio"]
            )
        for values in groups.values():
            if len(values) < min_runs:
                continue
            center = stats.median(values)
            if center <= 0:
                continue
            low, high = stats.bootstrap_ci_median(values)
            if (high - low) / 2 / center > target:
                return True
        return False

    def run_rounds(self, combos, min_runs: int, max_runs: int, target: float, warmup: int) -> None:
        if warmup and not self.rows:
            for warm in range(warmup):
                for combo in self._order(combos, 1000 + warm):
                    self.run(combo, 0, "", record=False)
        for round_no in range(1, max_runs + 1):
            if (
                round_no > min_runs
                and round_no > self.retry_through
                and not self._needs_more(min_runs, target)
            ):
                break
            started = time.monotonic()
            executed = 0
            for combo in self._order(combos, round_no):
                series_list = ("A", "B") if self.noise else ("",)
                if self.noise and round_no % 2 == 0:
                    series_list = ("B", "A")
                for series in series_list:
                    if self.run(combo, round_no, series, record=True) is not None:
                        executed += 1
            print(
                f"[bench] round {round_no}: {executed} trial(s) in {time.monotonic() - started:.1f}s",
                flush=True,
            )

    def write_skipped(self, unavailable) -> None:
        for tool in unavailable:
            key = (self.tier_name, "*", "*", tool.name, tool.config, "0", "")
            if key in self.existing:
                continue
            row = {
                "run_id": self.run_id,
                "timestamp": iso(utc_now()),
                "tier": self.tier_name,
                "corpus": "*",
                "file": "*",
                "tool": tool.name,
                "config": tool.config,
                "round": 0,
                "series": "",
                "status": "skipped",
                "notes": tool.reason or "not available",
            }
            self.writer.write(row)
            self.existing.add(key)
            self.rows.append(row)


# --------------------------------------------------------------------------
# Aggregation
# --------------------------------------------------------------------------


def round_aggregates(rows: list[dict], tier: str) -> list[dict]:
    """Per (corpus, tool, config, round, series) sums over the corpus files."""
    groups: dict[tuple, dict] = {}
    for row in rows:
        if row.get("tier") != tier or row.get("status") != "ok":
            continue
        try:
            key = (row["corpus"], row["tool"], row["config"], int(row["round"]), row.get("series", ""))
            original = int(float(row["orig_bytes"]))
            compressed = int(float(row["comp_bytes"]))
            compress_s = float(row["compress_s"])
            decompress_s = float(row["decompress_s"])
        except (TypeError, ValueError):
            continue
        group = groups.setdefault(key, {"orig": 0, "comp": 0, "csec": 0.0, "dsec": 0.0, "mem": 0.0})
        group["orig"] += original
        group["comp"] += compressed
        group["csec"] += compress_s
        group["dsec"] += decompress_s
        group["mem"] = max(
            group["mem"],
            float(row.get("compress_peak_rss_mib") or 0),
            float(row.get("decompress_peak_rss_mib") or 0),
        )
    aggregates = []
    for (corpus, tool, config, round_no, series), group in groups.items():
        if group["comp"] <= 0:
            continue
        aggregates.append(
            {
                "corpus": corpus,
                "tool": tool,
                "config": config,
                "round": round_no,
                "series": series,
                "orig": group["orig"],
                "comp": group["comp"],
                "ratio": group["orig"] / group["comp"],
                "compress_mbps": group["orig"] / 1e6 / group["csec"] if group["csec"] > 0 else 0.0,
                "decompress_mbps": group["orig"] / 1e6 / group["dsec"] if group["dsec"] > 0 else 0.0,
                "peak_rss_mib": group["mem"],
            }
        )
    return aggregates


def build_summary(rows: list[dict], tier: str) -> list[dict]:
    aggregates = round_aggregates(rows, tier)
    failure_counts: dict[tuple, dict] = {}
    for row in rows:
        if row.get("tier") != tier or row.get("status") in ("ok", "skipped"):
            continue
        counts = failure_counts.setdefault((row["corpus"], row["tool"], row["config"]), {"verify_fail": 0, "errors": 0})
        if row["status"] == "verify_fail":
            counts["verify_fail"] += 1
        else:
            counts["errors"] += 1
    groups: dict[tuple, list[dict]] = {}
    for aggregate in aggregates:
        groups.setdefault((aggregate["corpus"], aggregate["tool"], aggregate["config"]), []).append(aggregate)
    summary = []
    for (corpus, tool, config), items in sorted(groups.items()):
        ratios = [item["ratio"] for item in items]
        compress_speeds = [item["compress_mbps"] for item in items]
        decompress_speeds = [item["decompress_mbps"] for item in items]
        memories = [item["peak_rss_mib"] for item in items if item["peak_rss_mib"] > 0]
        ratio_lo, ratio_hi = stats.bootstrap_ci_median(ratios)
        c_lo, c_hi = stats.bootstrap_ci_median(compress_speeds)
        d_lo, d_hi = stats.bootstrap_ci_median(decompress_speeds)
        counts = failure_counts.get((corpus, tool, config), {})
        summary.append(
            {
                "tier": tier,
                "corpus": corpus,
                "tool": tool,
                "config": config,
                "n_rounds": len(items),
                "ratio_median": f"{stats.median(ratios):.6f}",
                "ratio_p10": f"{stats.p10(ratios):.6f}",
                "ratio_p90": f"{stats.p90(ratios):.6f}",
                "ratio_ci_lo": f"{ratio_lo:.6f}",
                "ratio_ci_hi": f"{ratio_hi:.6f}",
                "ratio_mad": f"{stats.robust_sigma(ratios):.6f}",
                "compress_mbps_median": f"{stats.median(compress_speeds):.3f}",
                "compress_mbps_p10": f"{stats.p10(compress_speeds):.3f}",
                "compress_mbps_p90": f"{stats.p90(compress_speeds):.3f}",
                "compress_mbps_ci_lo": f"{c_lo:.3f}",
                "compress_mbps_ci_hi": f"{c_hi:.3f}",
                "decompress_mbps_median": f"{stats.median(decompress_speeds):.3f}",
                "decompress_mbps_p10": f"{stats.p10(decompress_speeds):.3f}",
                "decompress_mbps_p90": f"{stats.p90(decompress_speeds):.3f}",
                "decompress_mbps_ci_lo": f"{d_lo:.3f}",
                "decompress_mbps_ci_hi": f"{d_hi:.3f}",
                "peak_rss_mib_median": f"{stats.median(memories):.2f}" if memories else "",
                "outliers": sum(1 for flag in stats.flag_outliers(ratios) if flag),
                "verify_fail": counts.get("verify_fail", 0),
                "errors": counts.get("errors", 0),
            }
        )
    return summary


def build_noise(rows: list[dict], tier: str) -> list[dict]:
    """A/A pairs: the same command measured as series A and series B."""
    aggregates = round_aggregates(rows, tier)
    pairs: dict[tuple, dict] = {}
    for aggregate in aggregates:
        key = (aggregate["corpus"], aggregate["tool"], aggregate["config"], aggregate["round"])
        pairs.setdefault(key, {})[aggregate["series"]] = aggregate["compress_mbps"]
    per_config: dict[tuple, dict] = {}
    for (corpus, tool, config, _round), pair in pairs.items():
        if "A" not in pair or "B" not in pair:
            continue
        bucket = per_config.setdefault((corpus, tool, config), {"A": [], "B": []})
        bucket["A"].append(pair["A"])
        bucket["B"].append(pair["B"])
    noise = []
    for (corpus, tool, config), bucket in sorted(per_config.items()):
        info = stats.aa_noise(bucket["A"], bucket["B"])
        noise.append(
            {
                "tier": tier,
                "corpus": corpus,
                "tool": tool,
                "config": config,
                "n_pairs": info["n"],
                "series_a_median": f"{stats.median(bucket['A']):.3f}",
                "series_b_median": f"{stats.median(bucket['B']):.3f}",
                "rel_diff": f"{info['rel_diff']:.6f}",
                "mde_rel": f"{info['mde_rel']:.6f}",
            }
        )
    return noise


# --------------------------------------------------------------------------
# Environment metadata
# --------------------------------------------------------------------------


def cpu_name() -> str:
    if os.name == "nt":
        try:
            import winreg

            with winreg.OpenKey(
                winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DESCRIPTION\System\CentralProcessor\0"
            ) as key:
                return str(winreg.QueryValueEx(key, "ProcessorNameString")[0]).strip()
        except OSError:
            pass
    return platform.processor() or platform.machine() or "unknown"


def _decode_console(data: bytes) -> str:
    """Decode console output: UTF-8 when valid, else the Windows OEM code page."""
    try:
        return data.decode("utf-8")
    except UnicodeDecodeError:
        pass
    encoding = "utf-8"
    if os.name == "nt":
        try:
            import ctypes

            encoding = f"cp{ctypes.windll.kernel32.GetOEMCP()}"
        except Exception:  # noqa: BLE001 - best effort, never fail the run
            encoding = "mbcs"
    return data.decode(encoding, "replace")


def power_plan() -> str | None:
    try:
        completed = subprocess.run(
            ["powercfg", "/getactivescheme"],
            capture_output=True,
            timeout=10,
            creationflags=NO_WINDOW,
        )
        text = _decode_console(completed.stdout).strip() or _decode_console(completed.stderr).strip()
        return text or None
    except (OSError, subprocess.TimeoutExpired):
        return None


def defender_realtime() -> str:
    if os.name != "nt":
        return "unknown"
    try:
        import winreg

        with winreg.OpenKey(
            winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\Microsoft\Windows Defender\Real-Time Protection"
        ) as key:
            disabled, _ = winreg.QueryValueEx(key, "DisableRealtimeMonitoring")
            return "disabled" if disabled else "enabled"
    except OSError:
        return "unknown"


def git_info() -> dict:
    def git(*argv):
        completed = subprocess.run(
            ["git", *argv], cwd=REPO_ROOT, capture_output=True, timeout=15, creationflags=NO_WINDOW
        )
        return completed.stdout.decode("utf-8", "replace").strip()

    try:
        return {"sha": git("rev-parse", "--short", "HEAD") or None, "dirty": bool(git("status", "--porcelain"))}
    except (OSError, subprocess.TimeoutExpired):
        return {"sha": None, "dirty": None}


def build_type_for(executable: str) -> str | None:
    path = Path(executable).resolve()
    for parent in list(path.parents)[:4]:
        cache = parent / "CMakeCache.txt"
        if cache.is_file():
            try:
                for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
                    if line.startswith("CMAKE_BUILD_TYPE:"):
                        return line.split("=", 1)[1].strip() or None
            except OSError:
                return None
    return None


def build_meta(args, tier_name: str, tier: dict, resolved_tools, spawn: dict, manifest: dict, run_id: str, started: datetime) -> dict:
    dgm_tools = [tool for tool in resolved_tools if tool.kind == "dgm"]
    return {
        "schema": 1,
        "harness": "digamma-bench",
        "tier": tier_name,
        "run_id": run_id,
        "started": iso(started),
        "command": " ".join(sys.argv),
        "environment": {
            "os": f"{platform.system()} {platform.release()} ({platform.version()})",
            "cpu": cpu_name(),
            "host": socket.gethostname(),
            "python": platform.python_version(),
            "git": git_info(),
            "build_type": build_type_for(args.dgm),
            "power_plan": power_plan(),
            "defender": defender_realtime(),
        },
        "dgm": {
            "path": args.dgm,
            "version": (dgm_tools[0].version if dgm_tools else None),
        },
        "tools": {
            tool.name: {
                "available": tool.available,
                "path": tool.executable,
                "version": tool.version,
                "reason": tool.reason,
            }
            for tool in resolved_tools
        },
        "spawn_overhead_s": spawn,
        "corpora": {
            entry["name"]: {
                "files": len(entry.get("files", [])),
                "bytes": sum(record["size"] for record in entry.get("files", [])),
            }
            for entry in manifest["corpora"]
        },
        "tier_config": tier,
        "noise": args.noise,
        "inject_fault": args.inject_fault,
        "resumed": args.resume,
    }


# --------------------------------------------------------------------------
# Estimate
# --------------------------------------------------------------------------


def _default_speeds(tool) -> tuple[float, float]:
    """(compress, decompress) MB/s guesses when there is no prior data."""
    if tool.kind == "dgm":
        if tool.level == 0:
            return 400.0, 500.0
        if tool.level is not None and tool.level <= 5:
            return 80.0, 300.0
        return 8.0, 300.0
    return 50.0, 200.0


def estimate_time(tier_name: str, tier: dict, corpora: list[dict], tools, prior_rows: list[dict]) -> None:
    spawn = 0.02
    # Per-trial cost measured by an earlier run of the same tier, if any.
    totals: dict[tuple, list[float]] = {}
    for row in prior_rows:
        if row.get("tier") == tier_name and row.get("status") == "ok":
            totals.setdefault((row["tool"], row["config"], row["corpus"]), []).append(float(row.get("total_s") or 0.0))
    prior = {key: stats.median(values) for key, values in totals.items()}

    min_runs = int(tier["runs"])
    max_runs = int(tier["max_runs"])
    warmup = int(tier["warmup"])
    total_min = total_max = 0.0
    print(f"[estimate] tier '{tier_name}': warmup {warmup}, runs {min_runs}..{max_runs}, target rel CI {tier['target_rel_ci']}")
    header = f"{'corpus':<14}{'tool':<12}{'files':>7}{'trials':>8}{'min':>9}{'max':>9}"
    print(header)
    for corpus in corpora:
        files = corpus.get("files", [])
        if not files:
            print(f"{corpus['name']:<14}(no files materialized; see bench/README.md)")
            continue
        for tool in tools:
            if not tool.available:
                continue
            cost = 0.0
            for record in files:
                known = prior.get((tool.name, tool.config, corpus["name"]))
                if known is not None:
                    cost += known
                else:
                    size = record["size"]
                    comp_speed, dec_speed = _default_speeds(tool)
                    cost += (
                        3 * spawn
                        + size / (comp_speed * 1e6)
                        + 2 * size / (dec_speed * 1e6)
                        + 2 * size / (500 * 1e6)
                    )
            trials = len(files) * (warmup + min_runs)
            worst = len(files) * (warmup + max_runs)
            low = cost * (warmup + min_runs)
            high = cost * (warmup + max_runs)
            total_min += low
            total_max += high
            print(f"{corpus['name']:<14}{tool.name:<12}{len(files):>7}{trials:>8}{fmt_seconds(low):>9}{fmt_seconds(high):>9}")
    print(f"[estimate] total: {fmt_seconds(total_min)} .. {fmt_seconds(total_max)} "
          f"(no adaptive extension: {fmt_seconds(total_min)})")


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------


def parse_args(argv: list[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Digamma benchmark harness (stdlib only).",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument("--tier", default="smoke", help="tier from matrix.json (smoke, quick)")
    parser.add_argument("--dgm", default="dgm", help="path to dgm(.exe)")
    parser.add_argument("--tools", help="comma-separated tool names; replaces the tier selection")
    parser.add_argument("--corpora", help="comma-separated corpus names; replaces the tier selection")
    parser.add_argument("--estimate", action="store_true", help="print a time estimate for the tier and exit")
    parser.add_argument("--resume", action="store_true", help="keep raw.csv; finished trials are skipped, failed ones retried")
    parser.add_argument("--allow-empty", action="store_true", help="exit 0 even when no trial can run")
    parser.add_argument("--noise", action="store_true", help="A/A noise-floor mode (each trial twice)")
    parser.add_argument("--runs", type=int, help="override the tier's minimum number of rounds")
    parser.add_argument("--max-runs", type=int, help="override the tier's maximum number of rounds")
    parser.add_argument("--results-dir", help="results directory (default bench/results/<tier>)")
    parser.add_argument("--seed", type=int, default=SHUFFLE_SEED, help="shuffle seed")
    parser.add_argument(
        "--inject-fault",
        choices=("none", "corrupt-archive", "compress-fail", "sha-mismatch"),
        default="none",
        help="testing only: inject a fault into the first recorded trial",
    )
    parser.add_argument("--verbose", action="store_true", help="print every recorded trial")
    args = parser.parse_args(argv)
    if args.runs is not None and args.runs < 1:
        parser.error("--runs must be >= 1")
    if args.max_runs is not None and args.max_runs < 1:
        parser.error("--max-runs must be >= 1")
    return args


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    matrix = load_matrix()
    if args.tier not in matrix["tiers"]:
        raise SystemExit(f"unknown tier '{args.tier}' (known: {', '.join(sorted(matrix['tiers']))})")
    tier_name = args.tier
    tier = matrix["tiers"][tier_name]
    args.dgm = resolve_dgm(args.dgm)

    manifest = gen_corpora.load_manifest()
    corpus_names = csv_list(args.corpora) or list(tier["corpora"])
    known_corpora = {entry["name"] for entry in manifest["corpora"]}
    unknown = [name for name in corpus_names if name not in known_corpora]
    if unknown:
        raise SystemExit(f"unknown corpus/corpora: {', '.join(unknown)} (known: {', '.join(sorted(known_corpora))})")
    corpora = []
    skipped_corpora = []
    for name in corpus_names:
        entry = gen_corpora.corpus_entry(manifest, name)
        available = [
            record
            for record in entry.get("files", [])
            if (CORPUS_DIR / name / record["path"]).is_file()
        ]
        if not available:
            skipped_corpora.append(name)
            if not args.estimate:
                print(
                    f"[bench] corpus '{name}' skipped (not materialized; see bench/README.md)",
                    file=sys.stderr,
                )
        elif len(available) != len(entry.get("files", [])):
            print(
                f"[bench] corpus '{name}': {len(available)}/{len(entry['files'])} file(s) present",
                file=sys.stderr,
            )
        narrowed = dict(entry)
        narrowed["files"] = available
        corpora.append(narrowed)

    all_tools = tools_mod.resolve_tools(matrix, args.dgm)
    selected_tools = tools_mod.select_tools(all_tools, csv_list(args.tools) or list(tier["tools"]))

    dgm_tools = [tool for tool in selected_tools if tool.kind == "dgm"]
    if dgm_tools and not any(tool.available for tool in dgm_tools) and not args.allow_empty:
        print(f"[bench] dgm executable not found: {args.dgm} (pass --dgm PATH)", file=sys.stderr)
        return 2

    if args.estimate:
        results_dir = Path(args.results_dir) if args.results_dir else RESULTS_ROOT / tier_name
        prior_rows = results.read_rows(results_dir / "raw.csv")
        estimate_time(tier_name, tier, corpora, selected_tools, prior_rows)
        return 0

    if not any(tool.available for tool in selected_tools):
        print("[bench] warning: no selected tool is available; only skipped rows will be recorded", file=sys.stderr)
        for tool in selected_tools:
            print(f"[bench]   {tool.name}: {tool.reason}", file=sys.stderr)

    errors = gen_corpora.verify_manifest(manifest, names=corpus_names)
    if errors:
        for error in errors[:10]:
            print(f"[bench] corpus: {error}", file=sys.stderr)
        print("[bench] corpora are stale; run: python bench/gen_corpora.py", file=sys.stderr)
        return 1

    results_dir = Path(args.results_dir) if args.results_dir else RESULTS_ROOT / tier_name
    results_dir.mkdir(parents=True, exist_ok=True)
    started = utc_now()
    run_id = started.strftime("%Y%m%dT%H%M%SZ") + f"-p{os.getpid()}"

    combos = [
        (entry["name"], record["path"], tool)
        for entry in corpora
        for record in entry.get("files", [])
        for tool in selected_tools
        if tool.available
    ]

    spawn: dict[str, float] = {}
    for tool in selected_tools:
        if not tool.available:
            continue
        key = tools_mod.shared_executable(tool, args.dgm)
        if key in spawn:
            continue
        version = tool.argv("version", {"dgm": args.dgm})
        if version is not None and version[0]:
            spawn[key] = timer.measure_spawn_overhead(version[0], runs=20)
            print(f"[bench] spawn overhead {tool.name}: {spawn[key] * 1000:.1f} ms", flush=True)

    min_runs = args.runs if args.runs is not None else int(tier["runs"])
    max_runs = args.max_runs if args.max_runs is not None else int(tier["max_runs"])
    max_runs = max(max_runs, min_runs)

    meta = build_meta(args, tier_name, tier, selected_tools, spawn, manifest, run_id, started)
    skipped = [tool.name for tool in selected_tools if not tool.available]
    meta["skipped_tools"] = skipped
    meta["skipped_corpora"] = skipped_corpora

    lock = results.Lock(results_dir / ".lock")
    try:
        lock.__enter__()
    except RuntimeError as exc:
        print(f"[bench] {exc}", file=sys.stderr)
        return 3
    try:
        raw_path = results_dir / "raw.csv"
        results.write_json_atomic(results_dir / "meta.json", meta)
        prior_rows = results.read_rows(raw_path) if args.resume else []
        if not args.resume and raw_path.is_file():
            raw_path.unlink()
        prior_final = results.final_rows(prior_rows)
        # Finished trials are ok/skipped; failed ones are retried on resume.
        existing = {
            results.row_key(row)
            for row in prior_final
            if row.get("status") in ("ok", "skipped")
        }
        # Force the round loop to revisit the last round that has a failed trial.
        retry_through = max(
            (
                int(row["round"])
                for row in prior_final
                if row.get("tier") == tier_name
                and row.get("status") in ("verify_fail", "error")
                and str(row.get("round", "")).isdigit()
            ),
            default=0,
        )
        rows = prior_rows
        with results.RawWriter(raw_path, append=args.resume) as writer:
            runner = Runner(
                tier_name=tier_name,
                tier=tier,
                tools=selected_tools,
                spawn=spawn,
                manifest=manifest,
                writer=writer,
                rows=rows,
                existing=existing,
                dgm=args.dgm,
                run_id=run_id,
                noise=args.noise,
                fault=args.inject_fault,
                retry_through=retry_through,
                seed=args.seed,
                verbose=args.verbose,
            )
            runner.write_skipped([tool for tool in selected_tools if not tool.available])
            if combos:
                runner.run_rounds(combos, min_runs, max_runs, float(tier["target_rel_ci"]), int(tier["warmup"]))
            all_rows = runner.rows
            failures = runner.failures

        if not failures:
            shutil.rmtree(TMP_DIR / run_id, ignore_errors=True)

        final = [row for row in results.final_rows(all_rows) if row.get("tier") == tier_name]
        summary = build_summary(final, tier_name)
        results.write_csv_atomic(results_dir / "summary.csv", results.SUMMARY_FIELDS, summary, "utf-8-sig")
        pareto = report.pareto_rows(summary)
        results.write_csv_atomic(results_dir / "pareto.csv", results.PARETO_FIELDS, pareto, "utf-8-sig")
        noise_rows = None
        if args.noise:
            noise_rows = build_noise(final, tier_name)
            results.write_csv_atomic(results_dir / "noise.csv", results.NOISE_FIELDS, noise_rows, "utf-8-sig")

        rejections: dict[tuple, int] = {}
        for row in final:
            if row["status"] in ("verify_fail", "error"):
                key = (row["corpus"], row["tool"], row["status"])
                rejections[key] = rejections.get(key, 0) + 1
        validity = {
            "rows": len(final),
            "ok": sum(1 for row in final if row["status"] == "ok"),
            "verify_fail": sum(1 for row in final if row["status"] == "verify_fail"),
            "error": sum(1 for row in final if row["status"] == "error"),
            "skipped": sum(1 for row in final if row["status"] == "skipped"),
            "skipped_tools": skipped,
            "skipped_corpora": skipped_corpora,
            "runs": min_runs,
            "max_runs": max_runs,
            "target_rel_ci": tier["target_rel_ci"],
            "rejections": [
                {"corpus": key[0], "tool": key[1], "status": key[2], "count": count}
                for key, count in sorted(rejections.items())
            ],
        }
        finished = utc_now()
        meta["finished"] = iso(finished)
        meta["duration_s"] = round((finished - started).total_seconds(), 3)
        results.write_json_atomic(results_dir / "meta.json", meta)
        report_text = report.build(meta, summary, validity, noise_rows)
        results.atomic_write_text(results_dir / "report.md", report_text, "utf-8")
    finally:
        lock.__exit__()

    print(f"[bench] raw:     {raw_path}")
    print(f"[bench] summary: {results_dir / 'summary.csv'}")
    print(f"[bench] report:  {results_dir / 'report.md'}")
    final_failures = sum(1 for row in final if row.get("status") in ("verify_fail", "error"))
    if not combos and not args.allow_empty:
        print(
            "[bench] no trial could run (no available tool or corpus); pass --allow-empty to accept",
            file=sys.stderr,
        )
        return 2
    if final_failures:
        print(f"[bench] {final_failures} failed trial(s) in the final state; see raw.csv", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
