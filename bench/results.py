#!/usr/bin/env python3
"""Result storage: raw/summary CSV, meta JSON, and the run lock.

Layout (per tier)::

    bench/results/<tier>/
        raw.csv       one row per trial (UTF-8, no BOM), append-only with --resume
        summary.csv   aggregates recomputed from raw (UTF-8 with BOM for Excel)
        noise.csv     A/A noise floor (only with --noise)
        pareto.csv    ratio x speed points (UTF-8 with BOM)
        meta.json     environment and tool versions of the last run
        report.md     human-readable report
        .lock         held while a run is active

Raw rows are flushed one by one so a crashed run loses at most the trial that
was in flight; summary/meta files are replaced atomically (write to a temp
file, then ``os.replace``).
"""

from __future__ import annotations

import csv
import io
import json
import os
import sys
import time
from pathlib import Path

RAW_FIELDS = [
    "run_id",
    "timestamp",
    "tier",
    "corpus",
    "file",
    "tool",
    "config",
    "round",
    "series",
    "status",
    "orig_bytes",
    "comp_bytes",
    "ratio",
    "compress_s",
    "test_s",
    "decompress_s",
    "verify_s",
    "total_s",
    "compress_mbps",
    "decompress_mbps",
    "compress_peak_rss_mib",
    "decompress_peak_rss_mib",
    "spawn_overhead_s",
    "input_sha256",
    "notes",
]

SUMMARY_FIELDS = [
    "tier",
    "corpus",
    "tool",
    "config",
    "n_rounds",
    "ratio_median",
    "ratio_p10",
    "ratio_p90",
    "ratio_ci_lo",
    "ratio_ci_hi",
    "ratio_mad",
    "compress_mbps_median",
    "compress_mbps_p10",
    "compress_mbps_p90",
    "compress_mbps_ci_lo",
    "compress_mbps_ci_hi",
    "decompress_mbps_median",
    "decompress_mbps_p10",
    "decompress_mbps_p90",
    "decompress_mbps_ci_lo",
    "decompress_mbps_ci_hi",
    "peak_rss_mib_median",
    "outliers",
    "verify_fail",
    "errors",
]

NOISE_FIELDS = [
    "tier",
    "corpus",
    "tool",
    "config",
    "n_pairs",
    "series_a_median",
    "series_b_median",
    "rel_diff",
    "mde_rel",
]

PARETO_FIELDS = [
    "tier",
    "corpus",
    "tool",
    "config",
    "kind",
    "ratio_median",
    "compress_mbps_median",
    "decompress_mbps_median",
    "pareto_front",
]

KEY_FIELDS = ("tier", "corpus", "file", "tool", "config", "round", "series")


def row_key(row: dict) -> tuple:
    return tuple(str(row.get(field, "")) for field in KEY_FIELDS)


def atomic_write_text(path: Path, text: str, encoding: str = "utf-8") -> None:
    tmp = path.with_name(path.name + ".tmp")
    with open(tmp, "w", encoding=encoding, newline="") as handle:
        handle.write(text)
    os.replace(tmp, path)


def csv_text(fields: list[str], rows: list[dict], encoding: str = "utf-8") -> str:
    buffer = io.StringIO(newline="")
    writer = csv.DictWriter(buffer, fieldnames=fields, extrasaction="ignore")
    writer.writeheader()
    writer.writerows(rows)
    text = buffer.getvalue()
    if encoding == "utf-8-sig":
        text = "\ufeff" + text
    return text


def write_csv_atomic(path: Path, fields: list[str], rows: list[dict], encoding: str = "utf-8") -> None:
    atomic_write_text(path, csv_text(fields, rows, encoding), encoding="utf-8")


def write_json_atomic(path: Path, payload: dict) -> None:
    atomic_write_text(path, json.dumps(payload, indent=2, ensure_ascii=False) + "\n", "utf-8")


def read_rows(path: Path) -> list[dict]:
    if not path.is_file():
        return []
    with open(path, encoding="utf-8", newline="") as handle:
        return [dict(row) for row in csv.DictReader(handle)]


def final_rows(rows: list[dict]) -> list[dict]:
    """Keep the last row per trial key.

    ``raw.csv`` is append-only, so a retried trial appears several times;
    the last occurrence is its final state.
    """
    final: dict[tuple, dict] = {}
    for row in rows:
        final[row_key(row)] = row
    return list(final.values())


class RawWriter:
    """Append-only writer for raw.csv (UTF-8, no BOM), flushed per row."""

    @staticmethod
    def _drop_partial_tail(path: Path) -> bool:
        """Truncate a half-written last line left by an interrupted run."""
        with open(path, "rb+") as handle:
            handle.seek(0, os.SEEK_END)
            size = handle.tell()
            if size == 0:
                return False
            handle.seek(-1, os.SEEK_END)
            if handle.read(1) == b"\n":
                return False
            position = size
            last_newline = -1
            while position > 0 and last_newline < 0:
                step = min(65536, position)
                position -= step
                handle.seek(position)
                index = handle.read(step).rfind(b"\n")
                if index >= 0:
                    last_newline = position + index
            handle.truncate(last_newline + 1 if last_newline >= 0 else 0)
            return True

    def __init__(self, path: Path, append: bool) -> None:
        self.path = path
        has_rows = append and path.is_file() and path.stat().st_size > 0
        if has_rows and self._drop_partial_tail(path):
            has_rows = path.stat().st_size > 0
        mode = "a" if has_rows else "w"
        self._handle = open(path, mode, encoding="utf-8", newline="")
        self._writer = csv.DictWriter(self._handle, fieldnames=RAW_FIELDS, extrasaction="ignore")
        if not has_rows:
            self._writer.writeheader()
            self._handle.flush()

    def write(self, row: dict) -> None:
        self._writer.writerow(row)
        self._handle.flush()

    def close(self) -> None:
        self._handle.close()

    def __enter__(self) -> "RawWriter":
        return self

    def __exit__(self, *exc) -> None:
        self.close()


# --------------------------------------------------------------------------
# Lock
# --------------------------------------------------------------------------


def _pid_alive(pid: int) -> bool:
    if pid <= 0:
        return False
    if sys.platform == "win32":
        import ctypes
        from ctypes import wintypes

        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        handle = kernel32.OpenProcess(0x1000 | 0x00100000, False, pid)  # QUERY_LIMITED | SYNCHRONIZE
        if not handle:
            # Access denied means the process exists but we may not inspect it:
            # treat it as alive instead of reclaiming a live lock.
            return ctypes.get_last_error() == 5  # ERROR_ACCESS_DENIED
        try:
            exit_code = wintypes.DWORD()
            kernel32.GetExitCodeProcess(handle, ctypes.byref(exit_code))
            return exit_code.value == 259  # STILL_ACTIVE
        finally:
            kernel32.CloseHandle(handle)
    try:  # pragma: no cover - non-Windows
        os.kill(pid, 0)
        return True
    except OSError:
        return False


# An empty or unreadable lock file younger than this is considered held: the
# owner may not have written its PID yet.
LOCK_FRESH_SECONDS = 300.0


def _lock_holder(path: Path) -> int | None:
    """PID stored in the lock; None when empty/garbled, -1 when unreadable."""
    try:
        text = path.read_text(encoding="ascii").strip()
    except PermissionError:
        return -1
    except OSError:
        return -1
    if not text:
        return None
    try:
        return int(text)
    except ValueError:
        return None


def _lock_is_fresh(path: Path, seconds: float = LOCK_FRESH_SECONDS) -> bool:
    try:
        return (time.time() - path.stat().st_mtime) < seconds
    except OSError:
        return False


class Lock:
    """Exclusive lock file; a lock left by a dead process is reclaimed."""

    def __init__(self, path: Path) -> None:
        self.path = path

    def __enter__(self) -> "Lock":
        for _ in range(2):
            try:
                descriptor = os.open(self.path, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
            except FileExistsError:
                holder = _lock_holder(self.path)
                if holder == -1 or (holder is not None and _pid_alive(holder)):
                    raise RuntimeError(
                        f"another benchmark run holds {self.path}; "
                        "wait for it to finish or delete the lock if it is stale"
                    ) from None
                if holder is None and _lock_is_fresh(self.path):
                    raise RuntimeError(
                        f"lock {self.path} is empty or unreadable but recent; "
                        "if no run is active, delete it"
                    ) from None
                self.path.unlink(missing_ok=True)
                continue
            try:
                os.write(descriptor, str(os.getpid()).encode("ascii"))
            finally:
                os.close(descriptor)
            return self
        raise RuntimeError(f"could not acquire {self.path}")

    def __exit__(self, *exc) -> None:
        self.path.unlink(missing_ok=True)
