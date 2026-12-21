#!/usr/bin/env python3
"""Generate and verify the benchmark corpora.

Every corpus is deterministic: the same repository state and seeds always
produce the same bytes, so ``corpora.json`` can be regenerated and diffed.
Corpora live in ``bench/corpus/`` (gitignored); the manifest records each
file's size and SHA-256.

Corpus kinds (``kind`` in the manifest, default ``generated``):

* ``generated`` - built in memory by one of the generators below.
* ``local``     - copied from local files (e.g. the built ``dgm.exe`` and a
  few System32 DLLs). Missing sources simply mean the corpus is skipped.
* ``download``  - optional external corpora (enwik8, Silesia). Nothing is
  fetched unless ``--download`` is given; without it the harness stays
  offline and the corpus is skipped.

Usage:
    python bench/gen_corpora.py              # create/refresh corpora + manifest
    python bench/gen_corpora.py --check      # verify only, non-zero on mismatch
    python bench/gen_corpora.py --force      # regenerate everything
    python bench/gen_corpora.py --download   # also fetch kind=download corpora
"""

from __future__ import annotations

import argparse
import array
import hashlib
import io
import json
import math
import os
import random
import shutil
import struct
import sys
import tarfile
import urllib.parse
import urllib.request
import zipfile
import zlib
from pathlib import Path

BENCH_DIR = Path(__file__).resolve().parent
REPO_ROOT = BENCH_DIR.parent
CORPUS_DIR = BENCH_DIR / "corpus"
MANIFEST_PATH = BENCH_DIR / "corpora.json"

MIB = 1024 * 1024

# Directory names never scanned when a corpus is derived from the repository.
_SKIP_DIRS = {".git", ".vs", "out", "__pycache__", "corpus", "results", "tmp"}

# Bootstrap definitions, used only when corpora.json is missing. The checked-in
# corpora.json is the source of truth once it exists.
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
    {
        "name": "text-big-8m",
        "kind": "generated",
        "generator": "mixed_text",
        "params": {"size": 8 * MIB, "seed": 4242, "lang": "mixed"},
    },
    {
        "name": "text-ru-1m",
        "kind": "generated",
        "generator": "mixed_text",
        "params": {"size": MIB, "seed": 777, "lang": "ru"},
    },
    {
        "name": "bin-exe",
        "kind": "local",
        "generator": "local_binaries",
        "params": {
            "files": ["build/agent-bench-corpora/bin/dgm.exe"],
            "system32": ["kernel32.dll", "ntdll.dll", "ucrtbase.dll", "msvcrt.dll"],
        },
    },
    {
        "name": "numeric-8m",
        "kind": "generated",
        "generator": "numeric_tables",
        "params": {"sine_bytes": 4 * MIB, "counter_bytes": 2 * MIB, "csv_bytes": 2 * MIB, "seed": 2025},
    },
    {
        "name": "mixed-16m",
        "kind": "generated",
        "generator": "mixed_binary",
        "params": {
            "size": 16 * MIB,
            "variants": 3,
            "seed": 555,
            "binary_source": "build/agent-bench-corpora/bin/dgm.exe",
        },
    },
    {
        "name": "precompressed-2m",
        "kind": "generated",
        "generator": "precompressed",
        "params": {"size": 2 * MIB, "seed": 99},
    },
    {
        "name": "media-raster",
        "kind": "generated",
        "generator": "media_raster",
        "params": {
            "seed": 611,
            "photo_width": 1024,
            "photo_height": 768,
            "screenshot_width": 640,
            "screenshot_height": 512,
            "palette_width": 512,
            "palette_height": 512,
            "gray16_width": 512,
            "gray16_height": 512,
        },
    },
    {
        "name": "media-pcm",
        "kind": "generated",
        "generator": "media_pcm",
        "params": {
            "seed": 612,
            "music_rate": 44100,
            "speech_rate": 22050,
            "music_seconds": 10.0,
            "silence_seconds": 4.0,
            "speech_seconds": 6.0,
            "music8_seconds": 8.0,
            "speech24_seconds": 4.0,
            "music24_seconds": 3.0,
        },
    },
    {
        "name": "media-meta",
        "kind": "generated",
        "generator": "media_meta",
        "params": {
            "png": {
                "seed": 613,
                "width": 256,
                "height": 192,
                "text_bytes": 280000,
                "ztext_bytes": 140000,
            },
            "tiff": {
                "seed": 614,
                "width": 320,
                "height": 240,
                "maker_note_bytes": 180000,
                "comment_bytes": 90000,
            },
            "wav": {"seed": 615, "seconds": 2.0},
        },
    },
    {
        "name": "media-mixed",
        "kind": "generated",
        "generator": "media_mixed",
        "params": {
            "seed": 616,
            "text_bytes": 2 * MIB,
            "json_bytes": 128 * 1024,
            "random_bytes": 2560 * 1024,
            "zip_text_bytes": 2 * MIB,
            "zip_random_bytes": 512 * 1024,
            "raster": {
                "seed": 617,
                "photo_width": 512,
                "photo_height": 384,
                "screenshot_width": 320,
                "screenshot_height": 240,
                "palette_width": 256,
                "palette_height": 256,
                "gray16_width": 256,
                "gray16_height": 256,
            },
            "pcm": {
                "seed": 618,
                "music_rate": 44100,
                "speech_rate": 22050,
                "music_seconds": 3.0,
                "silence_seconds": 1.0,
                "speech_seconds": 2.0,
                "music8_seconds": 2.0,
                "speech24_seconds": 1.0,
                "music24_seconds": 1.0,
            },
        },
    },
    {
        "name": "enwik8",
        "kind": "download",
        "generator": "download",
        "params": {
            "url": "http://mattmahoney.net/dc/enwik8.zip",
            "archive": "enwik8.zip",
            "extract": "zip",
            "size": 36445475,
            "sha256": "547994d9980ebed1288380d652999f38a14fe291a6247c157c3d33d4932534bc",
            "notes": "first 100 MB of the 2006 English Wikipedia dump; the official page publishes MD5/SHA-1 only, the SHA-256 was computed from the official URL on 2026-12-20",
        },
    },
    {
        "name": "silesia",
        "kind": "download",
        "generator": "download",
        "params": {
            "url": "http://mattmahoney.net/dc/silesia.zip",
            "archive": "silesia.zip",
            "extract": "zip",
            "size": 67633896,
            "sha256": "7d1dd71bfecda66a0ca30d863ed031809f67ecf12717a60fe72c1cc39e28434e",
            "notes": "12-file Silesia corpus mirror; the official page publishes per-file MD5 only, the SHA-256 was computed from the official URL on 2026-12-20",
        },
    },
]


# --------------------------------------------------------------------------
# Helpers
# --------------------------------------------------------------------------


def entry_kind(entry: dict) -> str:
    """Corpus kind: ``generated`` (default), ``local`` or ``download``."""
    return str(entry.get("kind", "generated"))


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


# -- synthetic text ---------------------------------------------------------

_EN_WORDS = (
    "the of and to in is that for with as on by at from this be are or an it not have has was were "
    "which can will one all their but more when there what about into than them these so some could "
    "other such only own also data compression archive block stream codec file size speed memory "
    "entropy table range header checksum error format container structure metadata compressed window "
    "dictionary match length offset probability symbol model encode decode pipeline chunk buffer"
).split()

_RU_WORDS = (
    "данные архив сжатие алгоритм поток блок файл размер скорость память кодек таблица вероятность "
    "символ модель диапазон заголовок контрольный сумма проверка ошибка формат контейнер структура "
    "метаданные сжатый распаковка байт окно словарь совпадение длина смещение энтропия кодирование "
    "декодирование командная строка параметр уровень качество время процессор ядро кэш диск"
).split()

_REGIONS = ("eu-west", "eu-central", "us-east", "us-west", "ap-south", "sa-east", "ru-central")
_FLAGS = ("ok", "retry", "skip", "warn")


def _sentence(rng: random.Random, words: list[str], low: int = 5, high: int = 16) -> str:
    picked = [rng.choice(words) for _ in range(rng.randint(low, high))]
    picked[0] = picked[0][:1].upper() + picked[0][1:]
    return " ".join(picked) + rng.choice((". ", ". ", ". ", "? ", "! ", "; "))


def _paragraph(rng: random.Random, words: list[str], sentences: int | None = None) -> str:
    count = sentences if sentences is not None else rng.randint(2, 6)
    return "".join(_sentence(rng, words) for _ in range(count)) + "\n\n"


def _markdown_block(rng: random.Random) -> str:
    style = rng.randrange(4)
    if style == 0:
        title = " ".join(rng.choice(_EN_WORDS) for _ in range(rng.randint(2, 5))).title()
        body = _paragraph(rng, _EN_WORDS, rng.randint(1, 3))
        if rng.random() < 0.4:
            body += "> " + _sentence(rng, _RU_WORDS) + "\n\n"
        return f"## {title}\n\n{body}"
    if style == 1:
        words = _EN_WORDS if rng.random() < 0.7 else _RU_WORDS
        items = "\n".join(f"- {_sentence(rng, words)}" for _ in range(rng.randint(3, 8)))
        return f"### Notes\n\n{items}\n\n"
    if style == 2:
        rows = "\n".join(
            f"| {rng.choice(_EN_WORDS)} | {rng.uniform(0, 1e6):.3f} | {rng.choice(_FLAGS)} |"
            for _ in range(rng.randint(3, 10))
        )
        return f"| key | value | note |\n|---|---|---|\n{rows}\n\n"
    return "```text\n" + _paragraph(rng, _EN_WORDS, 2) + "```\n\n"


def _json_block(rng: random.Random, index: int) -> str:
    records = []
    for item in range(rng.randint(3, 10)):
        record = {
            "id": index * 100 + item,
            "region": rng.choice(_REGIONS),
            "name": " ".join(rng.choice(_EN_WORDS) for _ in range(rng.randint(1, 3))),
            "value": round(rng.uniform(0.0, 1000.0), 3),
            "flags": [rng.choice(_FLAGS) for _ in range(rng.randint(0, 3))],
        }
        if rng.random() < 0.35:
            record["title_ru"] = " ".join(rng.choice(_RU_WORDS) for _ in range(3))
        records.append(record)
    return json.dumps(records, ensure_ascii=False, indent=2) + "\n\n"


def _repo_code_sources() -> list[str]:
    sources = []
    for rel in repo_files({".cpp", ".hpp"}):
        try:
            sources.append((REPO_ROOT / rel).read_text(encoding="utf-8", errors="replace"))
        except OSError:
            continue
    return sources


def _code_block(rng: random.Random, sources: list[str]) -> str:
    if not sources:
        return ""
    lines = rng.choice(sources).splitlines()
    if len(lines) > 60:
        start = rng.randrange(0, len(lines) - 40)
        lines = lines[start : start + rng.randint(15, 45)]
    fence = rng.choice(("cpp", "cpp", "hpp"))
    return f"```{fence}\n" + "\n".join(lines) + "\n```\n\n"


def gen_mixed_text(params: dict) -> dict[str, bytes]:
    """Realistic-looking text: prose (EN/RU), Markdown, JSON, C++ snippets."""
    size = int(params["size"])
    seed = int(params["seed"])
    lang = str(params.get("lang", "mixed"))
    rng = random.Random(seed)
    sources = _repo_code_sources()
    parts: list[str] = []
    total = 0
    index = 0
    while total < size:
        roll = rng.random()
        if lang == "ru":
            if roll < 0.55:
                chunk = _paragraph(rng, _RU_WORDS)
            elif roll < 0.68:
                chunk = _markdown_block(rng)
            elif roll < 0.80:
                chunk = _json_block(rng, index)
            elif roll < 0.90:
                chunk = _code_block(rng, sources)
            else:
                chunk = _paragraph(rng, _EN_WORDS, 2)
        else:
            if roll < 0.38:
                chunk = _paragraph(rng, _EN_WORDS)
            elif roll < 0.58:
                chunk = _paragraph(rng, _RU_WORDS)
            elif roll < 0.70:
                chunk = _markdown_block(rng)
            elif roll < 0.80:
                chunk = _json_block(rng, index)
            elif roll < 0.93:
                chunk = _code_block(rng, sources)
            else:
                chunk = _sentence(rng, _EN_WORDS) + "\n"
        parts.append(chunk)
        total += len(chunk.encode("utf-8"))
        index += 1
    return {"text.md": "".join(parts).encode("utf-8")}


# -- numeric / tabular ------------------------------------------------------


def _pack_f64(values) -> bytes:
    data = array.array("d", values)
    if sys.byteorder != "little":
        data.byteswap()
    return data.tobytes()


def _pack_u32(values) -> bytes:
    data = array.array("I", values)
    if data.itemsize != 4:
        return b"".join(int(value).to_bytes(4, "little") for value in values)
    if sys.byteorder != "little":
        data.byteswap()
    return data.tobytes()


def gen_numeric_tables(params: dict) -> dict[str, bytes]:
    """float64 sine, u32 counters and a CSV-like table."""
    sine_bytes = int(params["sine_bytes"])
    counter_bytes = int(params["counter_bytes"])
    csv_bytes = int(params["csv_bytes"])
    seed = int(params["seed"])
    sine = [
        math.sin(2.0 * math.pi * (i % 1024) / 1024.0) * (0.8 + 0.2 * math.sin(i / 5000.0))
        + 0.05 * math.sin(i * 0.37)
        for i in range(sine_bytes // 8)
    ]
    counters = [
        0xFFFFFFFF if i % 4093 == 0 else (i // 5) % 100000 for i in range(counter_bytes // 4)
    ]
    rng = random.Random(seed)
    lines = ["id,epoch,region,lat,lon,value,flag"]
    total = len(lines[0]) + 1
    index = 0
    while total < csv_bytes:
        line = (
            f"{index},{1700000000 + index * 30},{rng.choice(_REGIONS)},"
            f"{rng.uniform(-90, 90):.5f},{rng.uniform(-180, 180):.5f},"
            f"{rng.gauss(100, 15):.3f},{rng.choice(_FLAGS)}"
        )
        lines.append(line)
        total += len(line) + 1
        index += 1
    return {
        "sine.f64": _pack_f64(sine),
        "counters.u32": _pack_u32(counters),
        "table.csv": ("\n".join(lines) + "\n").encode("utf-8"),
    }


# -- mixed binary -----------------------------------------------------------


def _cyclic_slice(data: bytes, offset: int, length: int) -> bytes:
    if not data:
        return b""
    start = offset % len(data)
    if start + length <= len(data):
        return data[start : start + length]
    out = bytearray(data[start:])
    while len(out) < length:
        out += data[: length - len(out)]
    return bytes(out[:length])


def _binary_payload(rng: random.Random, source: str | None) -> bytes:
    if source:
        path = Path(source)
        if not path.is_absolute():
            path = REPO_ROOT / path
        if path.is_file():
            return path.read_bytes()
    return rng.randbytes(MIB)


def gen_mixed_binary(params: dict) -> dict[str, bytes]:
    """Large mixed files: text, binary, numbers and noise in varying shares."""
    size = int(params["size"])
    seed = int(params["seed"])
    variants = int(params.get("variants", 3))
    rng = random.Random(seed)
    text = b"".join(gen_mixed_text({"size": 2 * MIB, "seed": seed + 1, "lang": "mixed"}).values())
    numbers = b"".join(
        gen_numeric_tables(
            {"sine_bytes": MIB, "counter_bytes": MIB // 2, "csv_bytes": MIB // 2, "seed": seed + 2}
        ).values()
    )
    binary = _binary_payload(rng, params.get("binary_source"))
    noise = rng.randbytes(2 * MIB)
    pools = {"text": text, "binary": binary, "numbers": numbers, "noise": noise}
    mixes = (
        (0.45, 0.20, 0.20, 0.15),
        (0.15, 0.45, 0.25, 0.15),
        (0.25, 0.15, 0.10, 0.50),
    )
    out: dict[str, bytes] = {}
    for variant in range(variants):
        shares = mixes[variant % len(mixes)]
        chunks: list[bytes] = []
        total = 0
        cursors = {key: 0 for key in pools}
        while total < size:
            for key, share in zip(pools, shares):
                want = max(1, int(size * share))
                chunks.append(_cyclic_slice(pools[key], cursors[key], want))
                cursors[key] += want
                total += want
        out[f"variant-{chr(ord('a') + variant)}.bin"] = b"".join(chunks)[:size]
    return out


# -- already compressed -----------------------------------------------------


def gen_precompressed(params: dict) -> dict[str, bytes]:
    """Random bytes wrapped in zlib: incompressible, exercises the STORE path."""
    rng = random.Random(int(params["seed"]))
    return {"data.z": zlib.compress(rng.randbytes(int(params["size"])), 9)}


# -- media: raster planes ---------------------------------------------------


def _clamp_u8(value: float) -> int:
    if value <= 0:
        return 0
    if value >= 255:
        return 255
    return int(value)


def _pack_u16(values) -> bytes:
    data = array.array("H", values)
    if data.itemsize != 2:
        return b"".join(int(value).to_bytes(2, "little") for value in values)
    if sys.byteorder != "little":
        data.byteswap()
    return data.tobytes()


def _noise_tile(rng: random.Random, size: int = 64) -> list[int]:
    return [rng.randint(-16, 16) for _ in range(size * size)]


def _raster_photo(width: int, height: int, rng: random.Random) -> bytes:
    """Smooth 2-D gradients with a little grain: photo-like RGB."""
    noise = _noise_tile(rng)
    columns = []
    for x in range(width):
        u = x / max(1, width - 1)
        columns.append((u, math.sin(u * 9.4 + 0.4), math.cos(u * 5.1 - 1.3)))
    out = bytearray(width * height * 3)
    pos = 0
    for y in range(height):
        v = y / max(1, height - 1)
        glow = 0.5 + 0.5 * math.sin(v * 6.0)
        for x in range(width):
            u, sx, cx = columns[x]
            grain = noise[((x * 13 + y * 7) & 63) * 64 + ((x * 5 + y * 11) & 63)] * 0.5
            r = 96 + 70 * (0.5 + 0.5 * math.sin(6.0 * u + 2.4 * v)) + 30 * sx + grain
            g = 88 + 80 * (0.5 + 0.5 * math.sin(5.0 * v + 1.7 * u + 1.0)) + 24 * cx + grain
            b = 116 + 60 * (0.5 + 0.5 * math.sin(4.0 * (u + v))) + 20 * (u - v) + 24 * glow + grain
            out[pos] = _clamp_u8(r)
            out[pos + 1] = _clamp_u8(g)
            out[pos + 2] = _clamp_u8(b)
            pos += 3
    return bytes(out)


def _raster_screenshot(width: int, height: int, rng: random.Random) -> bytes:
    """Flat UI panels and text-like runs: screenshot-like RGB."""
    image = bytearray(b"\xec\xee\xf1" * (width * height))

    def rect(x0: int, y0: int, w: int, h: int, color: tuple[int, int, int]) -> None:
        x0, y0 = max(0, x0), max(0, y0)
        x1, y1 = min(width, x0 + w), min(height, y0 + h)
        if x1 <= x0 or y1 <= y0:
            return
        row = bytes(color) * (x1 - x0)
        for y in range(y0, y1):
            start = (y * width + x0) * 3
            image[start : start + len(row)] = row

    rect(0, 0, width, 28, (32, 32, 38))
    rect(0, 28, 92, height - 28, (246, 246, 248))
    for index, color in enumerate(((214, 88, 80), (222, 196, 84), (92, 186, 104))):
        rect(10 + index * 14, 10, 9, 9, color)
    for index in range((height - 40) // 24):
        shade = (206, 210, 220) if index % 3 else (176, 198, 240)
        rect(8, 42 + index * 24, 78, 16, shade)
    margin = 104
    rect(margin, 44, width - margin - 12, 118, (255, 255, 255))
    panel = (width - margin - 18) // 2
    rect(margin, 174, panel, 96, (250, 250, 252))
    rect(margin + panel + 6, 174, panel, 96, (250, 250, 252))
    y = 52
    while y < 150:
        x = margin + 8
        while x < width - 24:
            run = rng.randint(18, 84)
            rect(x, y, min(run, width - 20 - x), 6, (58, 58, 68))
            x += run + rng.randint(5, 14)
        y += rng.randint(10, 16)
    for row in range(4):
        rect(margin + 8, 182 + row * 20, rng.randint(40, 120), 8, (120, 120, 132))
    return bytes(image)


def _raster_palette(width: int, height: int, rng: random.Random) -> bytes:
    """8-bit palette indices: flat colour fields, a dithered ramp and speckle."""
    bayer = ((0, 8, 2, 10), (12, 4, 14, 6), (3, 11, 1, 9), (15, 7, 13, 5))
    out = bytearray(width * height)
    pos = 0
    for y in range(height):
        band = (y * 6) // height
        for x in range(width):
            if band < 2:
                value = 0 if x < width // 3 else 7 if x < 2 * width // 3 else 15
                if height // 4 < y < height // 2 and x > width // 4:
                    value = 3
            elif band < 4:
                value = ((x * 24) // width + (y * 3) // height) & 31
            else:
                threshold = ((x * 7 + y * 3) % 32) / 32.0
                value = 40 + int(threshold * 20)
                if bayer[y & 3][x & 3] / 16.0 < threshold % 0.25:
                    value += 1
                if rng.random() < 0.02:
                    value = rng.randrange(256)
            out[pos] = value
            pos += 1
    return bytes(out)


def _raster_gray16(width: int, height: int, rng: random.Random) -> bytes:
    """16-bit grayscale: smooth field plus texture, little-endian samples."""
    values = array.array("H")
    for y in range(height):
        for x in range(width):
            field = 30000 + 12000 * math.sin(x / 41.0) * math.cos(y / 57.0)
            texture = 1800 * math.sin((x + 2 * y) / 7.0) + rng.randint(-700, 700)
            values.append(max(0, min(65535, int(field + texture))))
    return _pack_u16(values)


def gen_media_raster(params: dict) -> dict[str, bytes]:
    """Photo-like, screenshot-like, palette and 16-bit grayscale rasters."""
    rng = random.Random(int(params["seed"]))
    return {
        "photo-rgb.raw": _raster_photo(
            int(params["photo_width"]), int(params["photo_height"]), rng
        ),
        "screenshot-rgb.raw": _raster_screenshot(
            int(params["screenshot_width"]), int(params["screenshot_height"]), rng
        ),
        "palette-idx.raw": _raster_palette(
            int(params["palette_width"]), int(params["palette_height"]), rng
        ),
        "gray16.raw": _raster_gray16(
            int(params["gray16_width"]), int(params["gray16_height"]), rng
        ),
    }


# -- media: PCM audio -------------------------------------------------------


def _wav_chunk(kind: bytes, payload: bytes) -> bytes:
    chunk = kind + struct.pack("<I", len(payload)) + payload
    return chunk + b"\0" if len(payload) & 1 else chunk


def _wav_file(channels: int, rate: int, bits: int, data: bytes, extra_chunks=()) -> bytes:
    """Canonical PCM RIFF/WAVE: fmt, optional extra chunks, padded data chunk."""
    block_align = channels * (bits // 8)
    fmt = struct.pack("<HHIIHH", 1, channels, rate, rate * block_align, block_align, bits)
    body = _wav_chunk(b"fmt ", fmt)
    for chunk in extra_chunks:
        body += chunk
    body += _wav_chunk(b"data", data)
    return b"RIFF" + struct.pack("<I", 4 + len(body)) + b"WAVE" + body


def _music_samples(frames: int, rate: int) -> list[float]:
    """Sum of harmonics under a per-beat envelope: music-like."""
    notes = (0, 4, 7, 5, 9, 4, 0, 7)
    beat = max(1, rate // 2)
    samples: list[float] = []
    phase1 = phase2 = phase3 = 0.0
    for index in range(frames):
        chord = notes[(index // beat) % len(notes)]
        base = 110.0 * (2.0 ** (chord / 12.0))
        tick = (index % beat) / beat
        envelope = (1.0 - math.exp(-40.0 * tick)) * math.exp(-3.0 * tick)
        vibrato = 1.0 + 0.006 * math.sin(2.0 * math.pi * 5.2 * index / rate)
        step = 2.0 * math.pi * base * vibrato / rate
        phase1 += step
        phase2 += step * 1.5
        phase3 += step * 2.0
        samples.append(
            envelope * (0.5 * math.sin(phase1) + 0.28 * math.sin(phase2) + 0.16 * math.sin(phase3))
        )
    return samples


def _speech_samples(frames: int, rate: int, rng: random.Random) -> list[float]:
    """Formant-ish tones under a syllable envelope: speech-like."""
    samples: list[float] = []
    syllable = max(1, int(rate * 0.18))
    phase1 = phase2 = phase3 = 0.0
    for index in range(frames):
        t = index / rate
        f0 = 120.0 + 30.0 * math.sin(2.0 * math.pi * 0.7 * t) + 10.0 * math.sin(2.0 * math.pi * 3.1 * t)
        position = index % syllable
        envelope = math.sin(math.pi * position / syllable) ** 2
        if (index // syllable) % 7 == 6:
            envelope *= 0.08
        step = 2.0 * math.pi * f0 / rate
        phase1 += step
        phase2 += step * 2.4
        phase3 += step * 5.1
        samples.append(
            envelope
            * (
                0.55 * math.sin(phase1)
                + 0.25 * math.sin(phase2)
                + 0.08 * math.sin(phase3)
                + 0.02 * rng.uniform(-1.0, 1.0)
            )
        )
    return samples


def _pcm_bytes(samples: list[float], bits: int) -> bytes:
    """Quantize [-1, 1] floats: 8-bit unsigned, 16/24-bit signed little-endian."""
    if bits == 8:
        return bytes(max(0, min(255, int(round(128 + value * 127)))) for value in samples)
    if bits == 16:
        data = array.array(
            "h", (max(-32768, min(32767, int(round(value * 32767)))) for value in samples)
        )
        if sys.byteorder != "little":
            data.byteswap()
        return data.tobytes()
    if bits == 24:
        out = bytearray()
        for value in samples:
            signed = max(-8388608, min(8388607, int(round(value * 8388607))))
            out += (signed & 0xFFFFFF).to_bytes(3, "little")
        return bytes(out)
    raise ValueError(f"unsupported PCM width: {bits}")


def _stereo(samples: list[float], delay: int = 220, gain: float = 0.92) -> list[float]:
    """Interleave a channel and a delayed, slightly quieter copy: stereo width."""
    out: list[float] = []
    for index, value in enumerate(samples):
        out.append(value)
        out.append(samples[index - delay] * gain if index >= delay else 0.0)
    return out


def gen_media_pcm(params: dict) -> dict[str, bytes]:
    """WAV variants: stereo music, silence, mono speech, 8/16/24-bit."""
    rng = random.Random(int(params["seed"]))
    music_rate = int(params.get("music_rate", 44100))
    speech_rate = int(params.get("speech_rate", 22050))

    music = _music_samples(int(float(params["music_seconds"]) * music_rate), music_rate)
    silence_frames = int(float(params["silence_seconds"]) * music_rate)
    speech = _speech_samples(int(float(params["speech_seconds"]) * speech_rate), speech_rate, rng)
    # Odd sample count on purpose: the data chunk needs a pad byte.
    music8 = _music_samples((int(float(params["music8_seconds"]) * speech_rate) + 1) | 1, speech_rate)
    speech24 = _speech_samples(int(float(params["speech24_seconds"]) * speech_rate), speech_rate, rng)
    music24 = _music_samples(int(float(params["music24_seconds"]) * music_rate), music_rate)

    return {
        "music-stereo-16.wav": _wav_file(2, music_rate, 16, _pcm_bytes(_stereo(music), 16)),
        "silence-stereo-16.wav": _wav_file(2, music_rate, 16, b"\0" * (silence_frames * 4)),
        "speech-mono-16.wav": _wav_file(1, speech_rate, 16, _pcm_bytes(speech, 16)),
        "music-mono-8.wav": _wav_file(1, speech_rate, 8, _pcm_bytes(music8, 8)),
        "speech-mono-24.wav": _wav_file(1, speech_rate, 24, _pcm_bytes(speech24, 24)),
        "music-stereo-24.wav": _wav_file(2, music_rate, 24, _pcm_bytes(_stereo(music24), 24)),
    }


# -- media: metadata containers ---------------------------------------------


def _prose_bytes(rng: random.Random, target: int, words: list[str] | None = None) -> bytes:
    parts: list[str] = []
    total = 0
    while total < target:
        chunk = _paragraph(rng, words or (_EN_WORDS if rng.random() < 0.7 else _RU_WORDS))
        parts.append(chunk)
        total += len(chunk.encode("utf-8"))
    return "".join(parts).encode("utf-8")


def _png_chunk(kind: bytes, payload: bytes) -> bytes:
    return (
        struct.pack(">I", len(payload))
        + kind
        + payload
        + struct.pack(">I", zlib.crc32(kind + payload) & 0xFFFFFFFF)
    )


def _png_file(params: dict) -> bytes:
    """A valid PNG with tEXt, iTXt and zTXt chunks plus a noisy gradient."""
    rng = random.Random(int(params["seed"]))
    width, height = int(params["width"]), int(params["height"])
    rows = []
    for y in range(height):
        row = bytearray([0])
        for x in range(width):
            row += bytes(
                (
                    _clamp_u8(120 + 90 * math.sin(x / 24.0) + rng.randint(-4, 4)),
                    _clamp_u8(110 + 80 * math.sin(y / 19.0 + 1.0) + rng.randint(-4, 4)),
                    _clamp_u8(140 + 60 * math.sin((x + y) / 31.0) + rng.randint(-4, 4)),
                )
            )
        rows.append(bytes(row))
    image = zlib.compress(b"".join(rows), 6)
    text = _prose_bytes(rng, int(params["text_bytes"]))
    ztext = zlib.compress(_prose_bytes(rng, int(params["ztext_bytes"])), 6)
    chunks = [
        _png_chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)),
        _png_chunk(b"tEXt", b"Software\0digamma-bench media generator"),
        _png_chunk(b"tEXt", b"Author\0Digamma benchmark harness"),
        _png_chunk(b"iTXt", b"Comment\0\0\0en\0Comment\0" + text),
        _png_chunk(b"zTXt", b"Description\0\0" + ztext),
    ]
    return b"\x89PNG\r\n\x1a\n" + b"".join(chunks) + _png_chunk(b"IDAT", image) + _png_chunk(b"IEND", b"")


_TIFF_ASCII, _TIFF_SHORT, _TIFF_LONG, _TIFF_UNDEFINED = 2, 3, 4, 7
_TIFF_SIZES = {_TIFF_ASCII: 1, _TIFF_SHORT: 2, _TIFF_LONG: 4, _TIFF_UNDEFINED: 1}


def _tiff_ifd(entries: list[tuple[int, int, bytes]], start: int) -> tuple[bytes, int]:
    """Serialize an IFD at *start*; (tag, type, payload) entries.

    The element count is derived from the payload length; values longer than
    four bytes move to the value area behind the directory.
    """
    directory = bytearray(struct.pack("<H", len(entries)))
    values = bytearray()
    for tag, typ, payload in entries:
        count = len(payload) // _TIFF_SIZES[typ]
        if len(payload) <= 4:
            directory += struct.pack("<HHI", tag, typ, count) + payload.ljust(4, b"\0")
        else:
            offset = start + 2 + 12 * len(entries) + 4 + len(values)
            directory += struct.pack("<HHII", tag, typ, count, offset)
            values += payload
            if len(values) & 1:
                values += b"\0"
    directory += struct.pack("<I", 0)
    return bytes(directory) + bytes(values), start + len(directory) + len(values)


def _exif_blob(rng: random.Random, size: int) -> bytes:
    parts = [b"DIGAMMA\0", struct.pack("<II", 1, 0), b"media-corpus\0"]
    total = sum(len(part) for part in parts)
    while total < size:
        roll = rng.random()
        if roll < 0.3:
            piece = struct.pack("<I", rng.randrange(1 << 32))
        elif roll < 0.5:
            piece = rng.randbytes(rng.randint(4, 32))
        else:
            piece = _sentence(rng, _EN_WORDS).encode("ascii", "ignore")
        parts.append(piece)
        total += len(piece)
    return b"".join(parts)[:size]


def _tiff_file(params: dict) -> bytes:
    """Little-endian TIFF with an EXIF sub-IFD, MakerNote and UserComment."""
    rng = random.Random(int(params["seed"]))
    width, height = int(params["width"]), int(params["height"])
    strip = bytearray()
    for y in range(height):
        for x in range(width):
            strip += bytes(
                (
                    _clamp_u8(100 + 80 * math.sin(x / 18.0) + rng.randint(-6, 6)),
                    _clamp_u8(110 + 70 * math.cos(y / 23.0) + rng.randint(-6, 6)),
                    _clamp_u8(130 + 50 * math.sin((x - y) / 29.0) + rng.randint(-6, 6)),
                )
            )
    strip = bytes(strip)
    maker_note = _exif_blob(rng, int(params["maker_note_bytes"]))
    user_comment = b"ASCII\0\0\0" + _prose_bytes(rng, int(params["comment_bytes"]), _EN_WORDS)
    date_time = b"2024:05:17 12:34:56\0"

    def ifd0(exif_offset: int, strip_offset: int) -> list[tuple[int, int, bytes]]:
        return [
            (0x0100, _TIFF_LONG, struct.pack("<I", width)),
            (0x0101, _TIFF_LONG, struct.pack("<I", height)),
            (0x0102, _TIFF_SHORT, struct.pack("<HHH", 8, 8, 8)),
            (0x0103, _TIFF_SHORT, struct.pack("<H", 1)),
            (0x0106, _TIFF_SHORT, struct.pack("<H", 2)),
            (0x010E, _TIFF_ASCII, b"raster strip with EXIF metadata\0"),
            (0x0111, _TIFF_LONG, struct.pack("<I", strip_offset)),
            (0x0115, _TIFF_SHORT, struct.pack("<H", 3)),
            (0x0116, _TIFF_LONG, struct.pack("<I", height)),
            (0x0117, _TIFF_LONG, struct.pack("<I", len(strip))),
            (0x011C, _TIFF_SHORT, struct.pack("<H", 1)),
            (0x0131, _TIFF_ASCII, b"Digamma media corpus\0"),
            (0x0132, _TIFF_ASCII, date_time),
            (0x8769, _TIFF_LONG, struct.pack("<I", exif_offset)),
        ]

    exif_entries = [
        (0x9000, _TIFF_UNDEFINED, b"0232"),
        (0x9003, _TIFF_ASCII, b"2024:05:17 12:30:00\0"),
        (0x9004, _TIFF_ASCII, b"2024:05:17 12:31:11\0"),
        (0x927C, _TIFF_UNDEFINED, maker_note),
        (0x9286, _TIFF_UNDEFINED, user_comment),
        (0xA002, _TIFF_LONG, struct.pack("<I", width)),
        (0xA003, _TIFF_LONG, struct.pack("<I", height)),
    ]

    # IFD0 first: its size fixes the EXIF offset, the EXIF size fixes the strip.
    _, exif_start = _tiff_ifd(ifd0(0, 0), 8)
    _, strip_start = _tiff_ifd(exif_entries, exif_start)
    ifd0_bytes, _ = _tiff_ifd(ifd0(exif_start, strip_start), 8)
    exif_bytes, _ = _tiff_ifd(exif_entries, exif_start)
    return b"II" + struct.pack("<HI", 42, 8) + ifd0_bytes + exif_bytes + strip


def _wav_info_chunk(fields: list[tuple[bytes, bytes]]) -> bytes:
    payload = b"INFO"
    for key, text in fields:
        payload += key + struct.pack("<I", len(text)) + text
        if len(text) & 1:
            payload += b"\0"
    return _wav_chunk(b"LIST", payload)


def _wav_meta_file(params: dict) -> bytes:
    """A WAV with a LIST/INFO metadata chunk (one odd-sized field)."""
    rate = 22050
    samples = _music_samples(int(float(params["seconds"]) * rate), rate)
    info = _wav_info_chunk(
        [
            (b"INAM", b"Media corpus metadata sample"),
            (b"IART", b"Digamma benchmark"),
            (b"ICMT", b"odd length comment!"),
            (b"ICRD", b"2024-05-17"),
            (b"ISFT", b"bench/gen_corpora.py"),
            (b"IGNR", b"generated"),
        ]
    )
    return _wav_file(1, rate, 16, _pcm_bytes(samples, 16), extra_chunks=[info])


def gen_media_meta(params: dict) -> dict[str, bytes]:
    """Metadata-heavy containers: PNG text chunks, TIFF/EXIF, WAV LIST/INFO."""
    return {
        "text-chunks.png": _png_file(params["png"]),
        "exif-image.tif": _tiff_file(params["tiff"]),
        "info-music.wav": _wav_meta_file(params["wav"]),
    }


# -- media: mixed directory -------------------------------------------------


def gen_media_mixed(params: dict) -> dict[str, bytes]:
    """Text, raster, PCM and already-compressed payloads in one tree."""
    seed = int(params["seed"])
    rng = random.Random(seed)
    out: dict[str, bytes] = {}

    text = b"".join(
        gen_mixed_text({"size": int(params["text_bytes"]), "seed": seed + 1, "lang": "mixed"}).values()
    )
    out["text/notes.md"] = text

    json_parts: list[bytes] = []
    total = 0
    index = 0
    while total < int(params["json_bytes"]):
        block = _json_block(rng, index).encode("utf-8")
        json_parts.append(block)
        total += len(block)
        index += 1
    out["text/records.json"] = b"".join(json_parts)

    for name, payload in gen_media_raster(params["raster"]).items():
        out[f"raster/{name}"] = payload
    for name, payload in gen_media_pcm(params["pcm"]).items():
        out[f"pcm/{name}"] = payload

    out["compressed/random.bin"] = rng.randbytes(int(params["random_bytes"]))
    archive = io.BytesIO()
    with zipfile.ZipFile(archive, "w") as bundle:
        info = zipfile.ZipInfo("notes.txt", date_time=(2024, 1, 1, 0, 0, 0))
        info.compress_type = zipfile.ZIP_DEFLATED
        info.create_system = 0
        bundle.writestr(
            info,
            b"".join(
                gen_mixed_text({"size": int(params["zip_text_bytes"]), "seed": seed + 2, "lang": "mixed"}).values()
            ),
        )
        info = zipfile.ZipInfo("random.bin", date_time=(2024, 1, 1, 0, 0, 0))
        info.compress_type = zipfile.ZIP_STORED
        info.create_system = 0
        bundle.writestr(info, rng.randbytes(int(params["zip_random_bytes"])))
    out["compressed/archive.zip"] = archive.getvalue()
    return out


# -- local binaries ---------------------------------------------------------


def gen_local_binaries(params: dict) -> dict[str, bytes]:
    """The built dgm.exe plus explicitly listed System32 DLLs, when they exist."""
    out: dict[str, bytes] = {}
    artifacts = params.get("files", [])
    found_artifacts = 0
    for rel in artifacts:
        path = Path(rel)
        if not path.is_absolute():
            path = REPO_ROOT / path
        if path.is_file():
            out[path.name] = path.read_bytes()
            found_artifacts += 1
    if artifacts and found_artifacts == 0:
        # The build is the point of this corpus; without it the corpus is
        # skipped even if the system DLLs happen to be present.
        return {}
    system_root = Path(os.environ.get("SystemRoot", r"C:\Windows"))
    for name in params.get("system32", []):
        path = system_root / "System32" / name
        if path.is_file():
            out[name] = path.read_bytes()
    return out


GENERATORS = {
    "zeros": gen_zeros,
    "prng": gen_prng,
    "repo_sources": gen_repo_sources,
    "markdown_concat": gen_markdown_concat,
    "small_files": gen_small_files,
    "copy_tree": gen_copy_tree,
    "mixed_text": gen_mixed_text,
    "numeric_tables": gen_numeric_tables,
    "mixed_binary": gen_mixed_binary,
    "precompressed": gen_precompressed,
    "media_raster": gen_media_raster,
    "media_pcm": gen_media_pcm,
    "media_meta": gen_media_meta,
    "media_mixed": gen_media_mixed,
    "local_binaries": gen_local_binaries,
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
    """Return a list of problems (missing files, size or hash mismatches).

    Files of ``local``/``download`` corpora may be absent: those corpora are
    optional by design. Files that do exist must still match the manifest.
    """
    errors: list[str] = []
    selected = set(names) if names else None
    for entry in manifest["corpora"]:
        if selected is not None and entry["name"] not in selected:
            continue
        kind = entry_kind(entry)
        base = corpus_dir / entry["name"]
        for record in entry.get("files", []):
            path = base / record["path"]
            label = f"{entry['name']}/{record['path']}"
            if not path.is_file():
                if kind in ("local", "download"):
                    continue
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


def _check_member(name: str) -> None:
    pure = Path(name)
    if pure.is_absolute() or ".." in pure.parts:
        raise SystemExit(f"refusing unsafe archive member: {name}")


def _sync_download(entry: dict, force: bool, allow_download: bool) -> tuple[dict, list[str]]:
    """Fetch (optionally), verify and extract a kind=download corpus."""
    name = entry["name"]
    params = entry.get("params") or {}
    url = params.get("url")
    if not url:
        raise SystemExit(f"corpus '{name}' is kind=download but has no params.url")
    archive_name = params.get("archive") or Path(urllib.parse.urlparse(url).path).name
    cache = CORPUS_DIR / ".downloads" / name / archive_name
    base = CORPUS_DIR / name
    actions: list[str] = []

    if not cache.is_file():
        if not allow_download:
            return entry, [f"{name}: skipped (offline; run with --download to fetch {url})"]
        cache.parent.mkdir(parents=True, exist_ok=True)
        print(f"[corpus] {name}: downloading {url}")
        tmp = cache.with_name(cache.name + ".part")
        request = urllib.request.Request(url, headers={"User-Agent": "digamma-bench/1.0"})
        with urllib.request.urlopen(request, timeout=120) as response, open(tmp, "wb") as handle:
            shutil.copyfileobj(response, handle)
        os.replace(tmp, cache)
        actions.append(f"{name}: downloaded {archive_name} ({cache.stat().st_size} B)")

    size = cache.stat().st_size
    expected_size = params.get("size")
    if expected_size is not None and size != int(expected_size):
        raise SystemExit(f"{name}: downloaded size {size} != manifest size {expected_size}")
    expected_sha = params.get("sha256")
    if expected_sha:
        digest = sha256_file(cache)
        if digest != expected_sha:
            raise SystemExit(f"{name}: downloaded sha256 {digest} != manifest {expected_sha}")

    materialized = base.is_dir() and any(path.is_file() for path in base.rglob("*"))
    if force or not materialized:
        if base.exists():
            shutil.rmtree(base)
        base.mkdir(parents=True, exist_ok=True)
        extract = params.get("extract")
        if extract == "zip":
            with zipfile.ZipFile(cache) as archive:
                for member in archive.infolist():
                    _check_member(member.filename)
                archive.extractall(base)
            actions.append(f"{name}: extracted {archive_name}")
        elif str(extract or "").startswith("tar"):
            with tarfile.open(cache, "r:*") as archive:
                archive.extractall(base, filter="data")
            actions.append(f"{name}: extracted {archive_name}")
        else:
            shutil.copyfile(cache, base / archive_name)
            actions.append(f"{name}: copied {archive_name}")

    files = []
    for path in sorted(base.rglob("*")):
        if path.is_file():
            files.append(
                {
                    "path": path.relative_to(base).as_posix(),
                    "size": path.stat().st_size,
                    "sha256": sha256_file(path),
                }
            )
    updated = dict(entry)
    updated["files"] = files
    return updated, actions


def sync_corpus(entry: dict, force: bool, allow_download: bool) -> tuple[dict, list[str]]:
    name = entry["name"]
    kind = entry_kind(entry)
    if kind == "download":
        return _sync_download(entry, force, allow_download)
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

    if not data and kind == "local":
        actions.append(f"{name}: skipped (no local source files found; see bench/README.md)")

    updated = dict(entry)
    updated["files"] = files
    return updated, actions


def generate(manifest: dict, names: list[str] | None, force: bool, allow_download: bool = False) -> dict:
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
        updated, actions = sync_corpus(entry, force, allow_download)
        updated_entries.append(updated)
        total = sum(record["size"] for record in updated["files"])
        status = "" if updated["files"] else " [skipped]"
        print(f"[corpus] {entry['name']}: {len(updated['files'])} file(s), {total} B{status}")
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
    parser.add_argument(
        "--download",
        action="store_true",
        help="fetch corpora marked kind=download (default: offline, they are skipped)",
    )
    parser.add_argument("--offline", action="store_true", help="never use the network (the default)")
    args = parser.parse_args(argv)
    if args.download and args.offline:
        parser.error("--download and --offline are mutually exclusive")
    allow_download = args.download and not args.offline

    manifest = load_manifest()
    if args.check:
        if args.corpus:
            known = {entry["name"] for entry in manifest["corpora"]}
            unknown = [name for name in args.corpus if name not in known]
            if unknown:
                raise SystemExit(
                    f"unknown corpus '{unknown[0]}' (known: {', '.join(sorted(known))}); "
                    "run gen_corpora.py first to materialize it"
                )
        errors = verify_manifest(manifest, names=args.corpus)
        if errors:
            for error in errors:
                print(f"[corpus] {error}", file=sys.stderr)
            print(f"[corpus] {len(errors)} problem(s); run: python bench/gen_corpora.py", file=sys.stderr)
            return 1
        print("[corpus] all files match the manifest")
        return 0

    before = json.dumps(manifest, sort_keys=True)
    manifest = generate(manifest, args.corpus, args.force, allow_download)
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
