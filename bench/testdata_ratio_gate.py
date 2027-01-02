#!/usr/bin/env python3
"""Reproducible ratio/roundtrip report for C:\\projs\\Digamma\\test-data.

For each selected file this script:
  - measures original size
  - builds a DGM archive and records its size + compress/decompress time
  - builds a 7z LZMA2 archive (-t7z -m0=lzma2 -mx=5) and records the same
  - verifies SHA-256 roundtrip for both formats

Outputs a human-readable table to stdout and a machine-readable JSON report.

Examples:
  python bench/testdata_ratio_gate.py --max-files 2
  python bench/testdata_ratio_gate.py --all
  python bench/testdata_ratio_gate.py --skip-large-mb 100 --json-out bench/results/testdata_ratio.json
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from dataclasses import asdict, dataclass
from datetime import datetime, timezone
from pathlib import Path
from typing import Sequence

NO_WINDOW = subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0
DEFAULT_SKIP_LARGE_MB = 500
DEFAULT_DGM_LEVEL = 5
DEFAULT_DGM_CODEC = "dglz2"
SEVENZIP_ARGS = ["-t7z", "-m0=lzma2", "-mx=5"]


@dataclass
class ToolRun:
    archive_bytes: int | None = None
    ratio: float | None = None
    compress_s: float | None = None
    decompress_s: float | None = None
    sha256_ok: bool | None = None
    error: str | None = None
    command_compress: list[str] | None = None
    command_decompress: list[str] | None = None


@dataclass
class FileReport:
    name: str
    path: str
    original_bytes: int
    original_sha256: str
    skipped: bool = False
    skip_reason: str | None = None
    dgm: ToolRun | None = None
    sevenzip: ToolRun | None = None


def utc_now() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def sha256_file(path: Path, chunk: int = 1 << 20) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for block in iter(lambda: handle.read(chunk), b""):
            digest.update(block)
    return digest.hexdigest()


def fmt_bytes(value: int | None) -> str:
    if value is None:
        return "-"
    units = ["B", "KiB", "MiB", "GiB", "TiB"]
    size = float(value)
    for unit in units:
        if abs(size) < 1024.0 or unit == units[-1]:
            if unit == "B":
                return f"{int(size)} {unit}"
            return f"{size:.2f} {unit}"
        size /= 1024.0
    return f"{value} B"


def fmt_seconds(value: float | None) -> str:
    if value is None:
        return "-"
    return f"{value:.3f}s"


def fmt_ratio(value: float | None) -> str:
    if value is None or value <= 0:
        return "-"
    return f"{value:.4f}x"


def find_dgm(explicit: str | None) -> Path:
    if explicit:
        candidate = Path(explicit)
        if candidate.is_file():
            return candidate.resolve()
        found = shutil.which(explicit)
        if found:
            return Path(found).resolve()
        raise SystemExit(f"dgm executable not found: {explicit}")

    env = os.environ.get("DGM_EXE")
    if env:
        candidate = Path(env)
        if candidate.is_file():
            return candidate.resolve()

    found = shutil.which("dgm")
    if found:
        return Path(found).resolve()

    repo_root = Path(__file__).resolve().parents[1]
    candidates: list[Path] = []
    for pattern in ("build/*/bin/dgm.exe", "build/*/*/bin/dgm.exe", "build/bin/dgm.exe"):
        candidates.extend(repo_root.glob(pattern))
    # Prefer the most recently modified build.
    candidates = [p for p in candidates if p.is_file()]
    candidates.sort(key=lambda p: p.stat().st_mtime, reverse=True)
    if candidates:
        return candidates[0].resolve()
    raise SystemExit(
        "dgm executable not found. Pass --dgm PATH (or set DGM_EXE)."
    )


def find_7z(explicit: str | None) -> Path:
    if explicit:
        candidate = Path(explicit)
        if candidate.is_file():
            return candidate.resolve()
        found = shutil.which(explicit)
        if found:
            return Path(found).resolve()
        raise SystemExit(f"7z executable not found: {explicit}")

    for name in ("7z", "7za", "7zz", "7zr"):
        found = shutil.which(name)
        if found:
            return Path(found).resolve()

    common = [
        Path(r"C:\Program Files\7-Zip\7z.exe"),
        Path(r"C:\Program Files (x86)\7-Zip\7z.exe"),
    ]
    for candidate in common:
        if candidate.is_file():
            return candidate.resolve()
    raise SystemExit(
        "7z executable not found. Pass --7z PATH (common: C:\\Program Files\\7-Zip\\7z.exe)."
    )


def run_cmd(
    argv: Sequence[str],
    *,
    cwd: Path,
    timeout: float,
) -> tuple[int, float, str]:
    start = time.perf_counter()
    try:
        completed = subprocess.run(
            list(argv),
            cwd=str(cwd),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=timeout,
            creationflags=NO_WINDOW,
        )
        elapsed = time.perf_counter() - start
        tail = ""
        for stream in (completed.stdout, completed.stderr):
            text = stream.decode("utf-8", "replace")
            for line in text.splitlines():
                line = line.strip()
                if line:
                    tail = line[:300]
        return completed.returncode, elapsed, tail
    except subprocess.TimeoutExpired as exc:
        elapsed = time.perf_counter() - start
        return -1, elapsed, f"timeout after {timeout:.0f}s: {exc.cmd}"


def _safe_rmtree(path: Path) -> None:
    shutil.rmtree(path, ignore_errors=True)


def _locate_extracted(out_dir: Path, basename: str) -> Path | None:
    direct = out_dir / basename
    if direct.is_file():
        return direct
    matches = [p for p in out_dir.rglob("*") if p.is_file() and p.name == basename]
    if len(matches) == 1:
        return matches[0]
    # Fall back to the only file if there is exactly one.
    all_files = [p for p in out_dir.rglob("*") if p.is_file()]
    if len(all_files) == 1:
        return all_files[0]
    return matches[0] if matches else None


def measure_dgm(
    *,
    src: Path,
    original_bytes: int,
    original_sha256: str,
    dgm: Path,
    work_dir: Path,
    level: int,
    codec: str,
    timeout: float,
) -> ToolRun:
    run = ToolRun()
    work_dir.mkdir(parents=True, exist_ok=True)
    archive = work_dir / (src.name + ".dgm")
    out_dir = work_dir / "dgm_out"
    out_dir.mkdir(parents=True, exist_ok=True)

    compress_cmd = [
        str(dgm),
        "a",
        str(archive),
        src.name,
        f"-mx={level}",
        f"--codec={codec}",
    ]
    run.command_compress = compress_cmd
    code, elapsed, tail = run_cmd(compress_cmd, cwd=src.parent, timeout=timeout)
    run.compress_s = round(elapsed, 6)
    if code != 0 or not archive.is_file():
        run.error = f"compress failed (rc={code}): {tail}"
        return run

    run.archive_bytes = archive.stat().st_size
    run.ratio = (original_bytes / run.archive_bytes) if run.archive_bytes else None

    decompress_cmd = [str(dgm), "x", str(archive), "-o", str(out_dir), "-y"]
    run.command_decompress = decompress_cmd
    code, elapsed, tail = run_cmd(decompress_cmd, cwd=work_dir, timeout=timeout)
    run.decompress_s = round(elapsed, 6)
    if code != 0:
        run.error = f"decompress failed (rc={code}): {tail}"
        run.sha256_ok = False
        return run

    extracted = _locate_extracted(out_dir, src.name)
    if extracted is None:
        run.error = "decompress produced no output file"
        run.sha256_ok = False
        return run

    actual = sha256_file(extracted)
    run.sha256_ok = actual == original_sha256
    if not run.sha256_ok:
        run.error = f"sha256 mismatch: expected {original_sha256}, got {actual}"
    return run


def measure_7z(
    *,
    src: Path,
    original_bytes: int,
    original_sha256: str,
    sevenzip: Path,
    work_dir: Path,
    timeout: float,
) -> ToolRun:
    run = ToolRun()
    work_dir.mkdir(parents=True, exist_ok=True)
    archive = work_dir / (src.name + ".7z")
    out_dir = work_dir / "7z_out"
    out_dir.mkdir(parents=True, exist_ok=True)

    compress_cmd = [str(sevenzip), "a", *SEVENZIP_ARGS, str(archive), src.name]
    run.command_compress = compress_cmd
    code, elapsed, tail = run_cmd(compress_cmd, cwd=src.parent, timeout=timeout)
    run.compress_s = round(elapsed, 6)
    if code != 0 or not archive.is_file():
        run.error = f"compress failed (rc={code}): {tail}"
        return run

    run.archive_bytes = archive.stat().st_size
    run.ratio = (original_bytes / run.archive_bytes) if run.archive_bytes else None

    decompress_cmd = [str(sevenzip), "x", str(archive), f"-o{out_dir}", "-y"]
    run.command_decompress = decompress_cmd
    code, elapsed, tail = run_cmd(decompress_cmd, cwd=work_dir, timeout=timeout)
    run.decompress_s = round(elapsed, 6)
    if code != 0:
        run.error = f"decompress failed (rc={code}): {tail}"
        run.sha256_ok = False
        return run

    extracted = _locate_extracted(out_dir, src.name)
    if extracted is None:
        run.error = "decompress produced no output file"
        run.sha256_ok = False
        return run

    actual = sha256_file(extracted)
    run.sha256_ok = actual == original_sha256
    if not run.sha256_ok:
        run.error = f"sha256 mismatch: expected {original_sha256}, got {actual}"
    return run


def tool_version(argv: Sequence[str], timeout: float = 10.0) -> str | None:
    try:
        completed = subprocess.run(
            list(argv),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=timeout,
            creationflags=NO_WINDOW,
        )
    except (OSError, subprocess.TimeoutExpired):
        return None
    text = (completed.stdout or b"") + b"\n" + (completed.stderr or b"")
    for line in text.decode("utf-8", "replace").splitlines():
        line = line.strip()
        if line:
            return line[:200]
    return None


def collect_files(test_data: Path) -> list[Path]:
    if not test_data.exists():
        raise SystemExit(f"test-data path not found: {test_data}")
    if test_data.is_file():
        return [test_data]
    files = [p for p in test_data.rglob("*") if p.is_file()]
    # Stable, human-friendly order: by relative name.
    files.sort(key=lambda p: str(p.relative_to(test_data)).lower())
    return files


def render_table(reports: list[FileReport]) -> str:
    headers = [
        "file",
        "orig",
        "dgm",
        "dgm ratio",
        "dgm comp",
        "dgm decomp",
        "dgm sha256",
        "7z",
        "7z ratio",
        "7z comp",
        "7z decomp",
        "7z sha256",
    ]
    rows: list[list[str]] = []
    for r in reports:
        if r.skipped:
            rows.append([
                r.name,
                fmt_bytes(r.original_bytes),
                "SKIP",
                "-",
                "-",
                "-",
                "-",
                "SKIP",
                "-",
                "-",
                "-",
                r.skip_reason or "skipped",
            ])
            continue
        dgm = r.dgm or ToolRun()
        sz = r.sevenzip or ToolRun()
        rows.append([
            r.name,
            fmt_bytes(r.original_bytes),
            fmt_bytes(dgm.archive_bytes) if not dgm.error or dgm.archive_bytes else f"ERR",
            fmt_ratio(dgm.ratio),
            fmt_seconds(dgm.compress_s),
            fmt_seconds(dgm.decompress_s),
            ("OK" if dgm.sha256_ok else ("ERR" if dgm.sha256_ok is False else "-")),
            fmt_bytes(sz.archive_bytes) if not sz.error or sz.archive_bytes else "ERR",
            fmt_ratio(sz.ratio),
            fmt_seconds(sz.compress_s),
            fmt_seconds(sz.decompress_s),
            ("OK" if sz.sha256_ok else ("ERR" if sz.sha256_ok is False else "-")),
        ])

    widths = [len(h) for h in headers]
    for row in rows:
        for i, cell in enumerate(row):
            widths[i] = max(widths[i], len(cell))

    def fmt_row(row: list[str]) -> str:
        return "  ".join(cell.ljust(widths[i]) if i == 0 else cell.rjust(widths[i]) for i, cell in enumerate(row))

    sep = "  ".join("-" * w for w in widths)
    lines = [fmt_row(headers), sep]
    lines.extend(fmt_row(row) for row in rows)
    return "\n".join(lines)


def build_summary(reports: list[FileReport]) -> dict:
    selected = [r for r in reports if not r.skipped]
    errors = []
    for r in selected:
        if r.dgm and r.dgm.error:
            errors.append({"file": r.name, "tool": "dgm", "error": r.dgm.error})
        if r.sevenzip and r.sevenzip.error:
            errors.append({"file": r.name, "tool": "7z", "error": r.sevenzip.error})
        if r.dgm and r.dgm.sha256_ok is False:
            errors.append({"file": r.name, "tool": "dgm", "error": "sha256 mismatch"})
        if r.sevenzip and r.sevenzip.sha256_ok is False:
            errors.append({"file": r.name, "tool": "7z", "error": "sha256 mismatch"})

    def sum_field(tool_name: str, field: str) -> int:
        total = 0
        for r in selected:
            tool = getattr(r, tool_name)
            if tool is None:
                continue
            value = getattr(tool, field)
            if isinstance(value, int):
                total += value
        return total

    total_original = sum(r.original_bytes for r in selected)
    total_dgm = sum_field("dgm", "archive_bytes")
    total_7z = sum_field("sevenzip", "archive_bytes")
    return {
        "files_total": len(reports),
        "files_selected": len(selected),
        "files_skipped": len(reports) - len(selected),
        "total_original_bytes": total_original,
        "total_dgm_archive_bytes": total_dgm,
        "total_7z_archive_bytes": total_7z,
        "total_dgm_ratio": (total_original / total_dgm) if total_dgm else None,
        "total_7z_ratio": (total_original / total_7z) if total_7z else None,
        "all_dgm_sha256_ok": all((r.dgm.sha256_ok is True) for r in selected if r.dgm is not None),
        "all_7z_sha256_ok": all((r.sevenzip.sha256_ok is True) for r in selected if r.sevenzip is not None),
        "errors": errors,
    }


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    repo_root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(
        description="Ratio/roundtrip report for Digamma test-data (DGM vs 7z LZMA2).",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument(
        "--test-data",
        default=str(repo_root / "test-data"),
        help="Path to test-data directory (or a single file).",
    )
    parser.add_argument("--dgm", help="Path to dgm executable (auto-detected if omitted).")
    parser.add_argument("--7z", dest="sevenzip", help="Path to 7z executable (auto-detected if omitted).")
    parser.add_argument(
        "--skip-large-mb",
        type=float,
        default=DEFAULT_SKIP_LARGE_MB,
        help="Skip files larger than this size in MiB (ignored with --all).",
    )
    parser.add_argument("--all", action="store_true", help="Process all files (disables --skip-large-mb).")
    parser.add_argument("--max-files", type=int, help="Process at most N selected files (for smoke runs).")
    parser.add_argument(
        "--json-out",
        default=str(repo_root / "bench" / "results" / "testdata_ratio.json"),
        help="Where to write machine-readable JSON report.",
    )
    parser.add_argument("--md-out", help="Optional path to also write the table as Markdown.")
    parser.add_argument("--dgm-level", type=int, default=DEFAULT_DGM_LEVEL, help="DGM compression level (-mx).")
    parser.add_argument("--dgm-codec", default=DEFAULT_DGM_CODEC, help="DGM codec (--codec).")
    parser.add_argument("--timeout", type=float, default=3600.0, help="Per-command timeout in seconds.")
    parser.add_argument(
        "--work-dir",
        help="Directory for temporary archives/extracted files (default: auto temp dir, deleted on success).",
    )
    parser.add_argument(
        "--keep-work-dir",
        action="store_true",
        help="Do not delete the temporary work directory.",
    )
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    test_data = Path(args.test_data)
    if not test_data.is_absolute():
        test_data = (Path.cwd() / test_data).resolve()
    else:
        test_data = test_data.resolve()

    dgm = find_dgm(args.dgm)
    sevenzip = find_7z(args.sevenzip)

    files = collect_files(test_data)
    if not files:
        raise SystemExit(f"no files found in {test_data}")

    skip_bytes = None if args.all else int(args.skip_large_mb * 1024 * 1024)
    selected: list[Path] = []
    reports: list[FileReport] = []

    for path in files:
        size = path.stat().st_size
        rel = str(path.relative_to(test_data)) if test_data.is_dir() else path.name
        if skip_bytes is not None and size > skip_bytes:
            reports.append(
                FileReport(
                    name=rel,
                    path=str(path),
                    original_bytes=size,
                    original_sha256="",
                    skipped=True,
                    skip_reason=f"size {fmt_bytes(size)} > --skip-large-mb {args.skip_large_mb:g}",
                )
            )
            continue
        selected.append(path)

    if args.max_files is not None:
        if args.max_files < 0:
            raise SystemExit("--max-files must be >= 0")
        selected = selected[: args.max_files]

    if not selected and not reports:
        raise SystemExit("no files selected")

    dgm_ver = tool_version([str(dgm), "--version"])
    sz_ver = tool_version([str(sevenzip)], timeout=10.0)

    own_work_dir = args.work_dir is None
    if args.work_dir:
        work_root = Path(args.work_dir).resolve()
        work_root.mkdir(parents=True, exist_ok=True)
    else:
        work_root = Path(tempfile.mkdtemp(prefix="digamma-ratio-"))

    print(f"[ratio] test-data: {test_data}")
    print(f"[ratio] dgm:       {dgm}" + (f" ({dgm_ver})" if dgm_ver else ""))
    print(f"[ratio] 7z:        {sevenzip}" + (f" ({sz_ver})" if sz_ver else ""))
    print(f"[ratio] 7z args:   {' '.join(SEVENZIP_ARGS)}")
    print(f"[ratio] dgm args:  -mx={args.dgm_level} --codec={args.dgm_codec}")
    print(f"[ratio] skip:      {'ALL (no size limit)' if args.all else f'>{args.skip_large_mb:g} MiB'}")
    print(f"[ratio] selected:  {len(selected)} file(s), skipped: {sum(1 for r in reports if r.skipped)}")
    print(f"[ratio] work dir:  {work_root}")
    print()

    had_errors = False
    try:
        for index, path in enumerate(selected, start=1):
            rel = str(path.relative_to(test_data)) if test_data.is_dir() else path.name
            size = path.stat().st_size
            print(f"[{index}/{len(selected)}] {rel} ({fmt_bytes(size)})", flush=True)

            original_sha256 = sha256_file(path)
            file_work = work_root / f"{index:03d}_{_safe_name(rel)}"
            if file_work.exists():
                _safe_rmtree(file_work)
            file_work.mkdir(parents=True, exist_ok=True)

            dgm_run = measure_dgm(
                src=path,
                original_bytes=size,
                original_sha256=original_sha256,
                dgm=dgm,
                work_dir=file_work / "dgm",
                level=args.dgm_level,
                codec=args.dgm_codec,
                timeout=args.timeout,
            )
            sz_run = measure_7z(
                src=path,
                original_bytes=size,
                original_sha256=original_sha256,
                sevenzip=sevenzip,
                work_dir=file_work / "7z",
                timeout=args.timeout,
            )

            report = FileReport(
                name=rel,
                path=str(path),
                original_bytes=size,
                original_sha256=original_sha256,
                dgm=dgm_run,
                sevenzip=sz_run,
            )
            reports.append(report)

            status_parts = []
            if dgm_run.error:
                status_parts.append(f"DGM ERROR: {dgm_run.error}")
                had_errors = True
            else:
                status_parts.append(f"DGM {fmt_bytes(dgm_run.archive_bytes)} ratio={fmt_ratio(dgm_run.ratio)} sha256={'OK' if dgm_run.sha256_ok else 'FAIL'}")
            if sz_run.error:
                status_parts.append(f"7z ERROR: {sz_run.error}")
                had_errors = True
            else:
                status_parts.append(f"7z {fmt_bytes(sz_run.archive_bytes)} ratio={fmt_ratio(sz_run.ratio)} sha256={'OK' if sz_run.sha256_ok else 'FAIL'}")
            print("  " + " | ".join(status_parts), flush=True)

            # Clean per-file work dir on success to save space (large files).
            if not args.keep_work_dir and not dgm_run.error and not sz_run.error:
                _safe_rmtree(file_work)

    finally:
        # Keep root if asked or if there were errors (useful for debugging).
        pass

    # Preserve the original discovery order for skipped entries, but we appended
    # selected reports after skipped. Sort reports by name for stable display.
    # Actually keep discovery order: skipped were appended in discovery order,
    # selected appended in selection order. Merge them by original file order.
    order = {str(p.relative_to(test_data)).lower() if test_data.is_dir() else p.name.lower(): i for i, p in enumerate(files)}
    reports.sort(key=lambda r: order.get(r.name.lower(), 10**9))

    summary = build_summary(reports)
    table = render_table(reports)

    print()
    print(table)
    print()
    print(
        f"TOTAL: orig={fmt_bytes(summary['total_original_bytes'])} "
        f"dgm={fmt_bytes(summary['total_dgm_archive_bytes'])} ({fmt_ratio(summary['total_dgm_ratio'])}) "
        f"7z={fmt_bytes(summary['total_7z_archive_bytes'])} ({fmt_ratio(summary['total_7z_ratio'])})"
    )
    print(
        f"SHA256 roundtrip: dgm={'OK' if summary['all_dgm_sha256_ok'] else 'FAIL'} "
        f"7z={'OK' if summary['all_7z_sha256_ok'] else 'FAIL'}"
    )
    if summary["errors"]:
        print(f"Errors: {len(summary['errors'])}")
        for err in summary["errors"]:
            print(f"  - {err['file']} [{err['tool']}]: {err['error']}")

    result = {
        "schema": 1,
        "tool": "digamma-testdata-ratio-gate",
        "timestamp": utc_now(),
        "environment": {
            "os": f"{platform.system()} {platform.release()} ({platform.version()})",
            "cpu": platform.processor() or platform.machine(),
            "host": socket.gethostname(),
            "python": platform.python_version(),
        },
        "config": {
            "test_data": str(test_data),
            "dgm_exe": str(dgm),
            "dgm_version": dgm_ver,
            "dgm_level": args.dgm_level,
            "dgm_codec": args.dgm_codec,
            "sevenzip_exe": str(sevenzip),
            "sevenzip_version": sz_ver,
            "sevenzip_args": SEVENZIP_ARGS,
            "skip_large_mb": None if args.all else args.skip_large_mb,
            "all": args.all,
            "max_files": args.max_files,
            "timeout_s": args.timeout,
        },
        "summary": summary,
        "files": [asdict(r) for r in reports],
    }

    json_out = Path(args.json_out)
    if not json_out.is_absolute():
        json_out = (Path.cwd() / json_out).resolve()
    json_out.parent.mkdir(parents=True, exist_ok=True)
    json_out.write_text(json.dumps(result, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print(f"\nJSON: {json_out}")

    if args.md_out:
        md_out = Path(args.md_out)
        if not md_out.is_absolute():
            md_out = (Path.cwd() / md_out).resolve()
        md_out.parent.mkdir(parents=True, exist_ok=True)
        md_lines = [
            "# Digamma test-data ratio gate",
            "",
            f"- Timestamp: {result['timestamp']}",
            f"- Test data: `{test_data}`",
            f"- DGM: `{dgm}` ({dgm_ver or 'unknown version'})",
            f"- 7z: `{sevenzip}` ({sz_ver or 'unknown version'})",
            f"- DGM options: `-mx={args.dgm_level} --codec={args.dgm_codec}`",
            f"- 7z options: `{' '.join(SEVENZIP_ARGS)}`",
            "",
            "```",
            table,
            "```",
            "",
            f"**TOTAL:** orig={fmt_bytes(summary['total_original_bytes'])} "
            f"dgm={fmt_bytes(summary['total_dgm_archive_bytes'])} ({fmt_ratio(summary['total_dgm_ratio'])}) "
            f"7z={fmt_bytes(summary['total_7z_archive_bytes'])} ({fmt_ratio(summary['total_7z_ratio'])})",
            "",
            f"**SHA256 roundtrip:** dgm={'OK' if summary['all_dgm_sha256_ok'] else 'FAIL'} "
            f"7z={'OK' if summary['all_7z_sha256_ok'] else 'FAIL'}",
            "",
        ]
        md_out.write_text("\n".join(md_lines), encoding="utf-8")
        print(f"Markdown: {md_out}")

    if not args.keep_work_dir and own_work_dir and not had_errors:
        _safe_rmtree(work_root)
    elif own_work_dir:
        print(f"Work dir kept: {work_root}")

    return 1 if (had_errors or not summary["all_dgm_sha256_ok"] or not summary["all_7z_sha256_ok"]) else 0


def _safe_name(text: str, limit: int = 60) -> str:
    cleaned = "".join(ch if ch.isalnum() or ch in "._-" else "_" for ch in text)
    return cleaned[:limit] or "file"


if __name__ == "__main__":
    sys.exit(main())
