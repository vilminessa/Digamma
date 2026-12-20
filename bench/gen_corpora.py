#!/usr/bin/env python3
"""Generate and verify the benchmark corpora.

Every corpus is deterministic: the same repository state and seeds always
produce the same bytes, so ``corpora.json`` can be regenerated and diffed.
Corpora live in ``bench/corpus/`` (gitignored); the manifest records each
file's size and SHA-256.

Usage:
    python bench/gen_corpora.py            # create/refresh corpora + manifest
    python bench/gen_corpora.py --check    # verify only, non-zero on mismatch
    python bench/gen_corpora.py --force    # regenerate everything
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import random
import sys
from pathlib import Path

BENCH_DIR = Path(__file__).resolve().parent
REPO_ROOT = BENCH_DIR.parent
CORPUS_DIR = BENCH_DIR / "corpus"
MANIFEST_PATH = BENCH_DIR / "corpora.json"

MIB = 1024 * 1024

# Directory names never scanned when a corpus is derived from the repository.
_SKIP_DIRS = {".git", ".vs", "out", "__pycache__", "corpus", "results", "tmp"}

DEFAULT_CORPORA = [
    {"name": "zeros-8m", "generator": "zeros", "params": {"size": 8 * MIB}},
    {"name": "rand-8m", "generator": "prng", "params": {"size": 8 * MIB, "seed": 1337}},
    {
        "name": "repo-src",
        "generator": "repo_sources",
        "params": {"extensions": [".cpp", ".hpp", ".md"], "max_files": 25},
    },
    {
        "name": "text-repo",
        "generator": "markdown_concat",
        "params": {"extension": ".md"},
    },
    {
        "name": "small-files",
        "generator": "small_files",
        "params": {"count": 200, "min_size": 64, "max_size": 8192, "seed": 2024},
    },
]


# --------------------------------------------------------------------------
# Helpers
# --------------------------------------------------------------------------


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path, chunk: int = 1 << 20) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(chunk), b""):
            digest.update(block)
    return digest.hexdigest()


def repo_files(extensions: set[str]) -> list[Path]:
    """Repository files with one of *extensions*, sorted by POSIX path."""
    found: list[Path] = []
    for dirpath, dirnames, filenames in os.walk(REPO_ROOT):
        dirnames[:] = sorted(
            d for d in dirnames if d not in _SKIP_DIRS and not d.startswith("build")
        )
        for filename in sorted(filenames):
            path = Path(dirpath) / filename
            if path.suffix.lower() in extensions:
                found.append(path.relative_to(REPO_ROOT))
    return sorted(found, key=lambda p: p.as_posix())


# --------------------------------------------------------------------------
# Generators: each returns {relative path: bytes}
# --------------------------------------------------------------------------


def gen_zeros(params: dict) -> dict[str, bytes]:
    return {"data.bin": b"\0" * int(params["size"])}


def gen_prng(params: dict) -> dict[str, bytes]:
    rng = random.Random(int(params["seed"]))
    return {"data.bin": rng.randbytes(int(params["size"]))}


def gen_repo_sources(params: dict) -> dict[str, bytes]:
    extensions = {ext.lower() for ext in params["extensions"]}
    files = repo_files(extensions)
    limit = int(params.get("max_files", 25))
    if limit > 0 and len(files) > limit:
        if limit == 1:
            files = [files[0]]
        else:
            # Evenly spaced selection keeps the sample spread over the tree
            # and stays deterministic when files are added or removed.
            indexes = sorted({round(i * (len(files) - 1) / (limit - 1)) for i in range(limit)})
            files = [files[i] for i in indexes]
    return {path.as_posix(): (REPO_ROOT / path).read_bytes() for path in files}


def gen_markdown_concat(params: dict) -> dict[str, bytes]:
    extension = str(params["extension"])
    files = repo_files({extension})
    parts = [(REPO_ROOT / path).read_bytes() for path in files]
    return {"all.md": b"\n".join(parts)}


def gen_small_files(params: dict) -> dict[str, bytes]:
    rng = random.Random(int(params["seed"]))
    count = int(params["count"])
    low, high = int(params["min_size"]), int(params["max_size"])
    out: dict[str, bytes] = {}
    for index in range(count):
        size = rng.randint(low, high)
        out[f"f{index:03d}.bin"] = rng.randbytes(size)
    return out


def gen_copy_tree(params: dict) -> dict[str, bytes]:
    """Local corpus: every file under params['source'], recursively."""
    source = Path(params["source"])
    if not source.is_absolute():
        source = (REPO_ROOT / source).resolve()
    if not source.is_dir():
        raise FileNotFoundError(f"local corpus source is not a directory: {source}")
    out: dict[str, bytes] = {}
    for path in sorted(source.rglob("*")):
        if path.is_file():
            out[path.relative_to(source).as_posix()] = path.read_bytes()
    return out


GENERATORS = {
    "zeros": gen_zeros,
    "prng": gen_prng,
    "repo_sources": gen_repo_sources,
    "markdown_concat": gen_markdown_concat,
    "small_files": gen_small_files,
    "copy_tree": gen_copy_tree,
}


# --------------------------------------------------------------------------
# Manifest
# --------------------------------------------------------------------------


def load_manifest(path: Path = MANIFEST_PATH) -> dict:
    if path.is_file():
        with open(path, encoding="utf-8") as handle:
            manifest = json.load(handle)
    else:
        manifest = {"schema": 1, "corpora": []}
    manifest.setdefault("schema", 1)
    manifest.setdefault("corpora", [])
    return manifest


def save_manifest(manifest: dict, path: Path = MANIFEST_PATH) -> None:
    text = json.dumps(manifest, indent=2, ensure_ascii=False) + "\n"
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_text(text, encoding="utf-8", newline="\n")
    os.replace(tmp, path)


def corpus_entry(manifest: dict, name: str) -> dict | None:
    for entry in manifest["corpora"]:
        if entry["name"] == name:
            return entry
    return None


def verify_manifest(
    manifest: dict, corpus_dir: Path = CORPUS_DIR, names: list[str] | None = None
) -> list[str]:
    """Return a list of problems (missing files, size or hash mismatches)."""
    errors: list[str] = []
    selected = set(names) if names else None
    for entry in manifest["corpora"]:
        if selected is not None and entry["name"] not in selected:
            continue
        base = corpus_dir / entry["name"]
        for record in entry.get("files", []):
            path = base / record["path"]
            label = f"{entry['name']}/{record['path']}"
            if not path.is_file():
                errors.append(f"{label}: missing")
                continue
            size = path.stat().st_size
            if size != record["size"]:
                errors.append(f"{label}: size {size} != manifest {record['size']}")
                continue
            digest = sha256_file(path)
            if digest != record["sha256"]:
                errors.append(f"{label}: sha256 {digest[:12]}... != manifest {record['sha256'][:12]}...")
    return errors


def corpus_files(manifest: dict, name: str) -> list[dict]:
    entry = corpus_entry(manifest, name)
    return list(entry.get("files", [])) if entry else []


# --------------------------------------------------------------------------
# Generation
# --------------------------------------------------------------------------


def merged_definitions(manifest: dict) -> list[dict]:
    """Manifest entries win; defaults fill in corpora the manifest lacks."""
    definitions = [dict(entry) for entry in manifest["corpora"]]
    known = {entry["name"] for entry in definitions}
    for default in DEFAULT_CORPORA:
        if default["name"] not in known:
            definitions.append(dict(default))
    return definitions


def sync_corpus(entry: dict, force: bool) -> tuple[dict, list[str]]:
    name = entry["name"]
    generator = entry["generator"]
    if generator not in GENERATORS:
        raise SystemExit(f"unknown corpus generator '{generator}' for corpus '{name}'")
    data = GENERATORS[generator](entry.get("params") or {})
    base = CORPUS_DIR / name
    base.mkdir(parents=True, exist_ok=True)

    files: list[dict] = []
    actions: list[str] = []
    expected = set()
    for rel, payload in sorted(data.items()):
        expected.add(Path(rel))
        path = base / Path(rel)
        digest = sha256_bytes(payload)
        if force or not path.is_file() or sha256_file(path) != digest:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(payload)
            actions.append(f"{name}/{rel}: written ({len(payload)} B)")
        files.append({"path": Path(rel).as_posix(), "size": len(payload), "sha256": digest})

    # Drop files that the generator no longer produces (renamed sources etc.).
    for path in sorted(base.rglob("*"), reverse=True):
        if path.is_file() and path.relative_to(base) not in expected:
            path.unlink()
            actions.append(f"{name}/{path.relative_to(base).as_posix()}: removed (stale)")
        elif path.is_dir() and not any(path.iterdir()):
            path.rmdir()

    updated = dict(entry)
    updated["files"] = files
    return updated, actions


def generate(manifest: dict, names: list[str] | None, force: bool) -> dict:
    definitions = merged_definitions(manifest)
    selected = set(names) if names else None
    updated_entries = []
    known = {entry["name"] for entry in definitions}
    for name in selected or []:
        if name not in known:
            raise SystemExit(f"unknown corpus '{name}' (known: {', '.join(sorted(known))})")

    for entry in definitions:
        if selected is not None and entry["name"] not in selected:
            updated_entries.append(entry)
            continue
        updated, actions = sync_corpus(entry, force)
        updated_entries.append(updated)
        total = sum(record["size"] for record in updated["files"])
        print(f"[corpus] {entry['name']}: {len(updated['files'])} file(s), {total} B")
        for line in actions[:6]:
            print(f"         {line}")
        if len(actions) > 6:
            print(f"         ... {len(actions) - 6} more")

    manifest = dict(manifest)
    manifest["corpora"] = updated_entries
    return manifest


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Generate or verify benchmark corpora.")
    parser.add_argument("--check", action="store_true", help="verify files against the manifest, change nothing")
    parser.add_argument("--force", action="store_true", help="regenerate every selected corpus")
    parser.add_argument("--corpus", action="append", metavar="NAME", help="limit to one corpus (repeatable)")
    args = parser.parse_args(argv)

    manifest = load_manifest()
    if args.check:
        errors = verify_manifest(manifest, names=args.corpus)
        if errors:
            for error in errors:
                print(f"[corpus] {error}", file=sys.stderr)
            print(f"[corpus] {len(errors)} problem(s); run: python bench/gen_corpora.py", file=sys.stderr)
            return 1
        print("[corpus] all files match the manifest")
        return 0

    before = json.dumps(manifest, sort_keys=True)
    manifest = generate(manifest, args.corpus, args.force)
    if json.dumps(manifest, sort_keys=True) != before:
        save_manifest(manifest)
        print(f"[corpus] manifest updated: {MANIFEST_PATH}")
    else:
        print("[corpus] manifest unchanged")
    errors = verify_manifest(manifest, names=args.corpus)
    if errors:
        for error in errors:
            print(f"[corpus] {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
