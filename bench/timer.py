#!/usr/bin/env python3
"""High-resolution timing helpers.

``time.perf_counter`` is backed by the Windows QueryPerformanceCounter (QPC)
on Windows and by a monotonic clock elsewhere, so it is the timer used for
every wall-time measurement in the harness. Process spawn/init overhead is
measured separately so it can be subtracted from (or at least reported next
to) the per-trial numbers.
"""

from __future__ import annotations

import subprocess
import time
from statistics import median


def now() -> float:
    """Monotonic high-resolution timestamp in seconds."""
    return time.perf_counter()


def measure_spawn_overhead(argv: list[str], runs: int = 20, timeout: float = 30.0) -> float:
    """Median wall time of *runs* short process launches (seconds).

    The command is expected to be cheap (e.g. ``dgm --version``); it measures
    the cost of CreateProcess + loader + runtime init, i.e. the floor of every
    trial in the benchmark.
    """
    samples: list[float] = []
    for _ in range(max(1, runs)):
        start = now()
        try:
            subprocess.run(
                argv,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=timeout,
                creationflags=subprocess.CREATE_NO_WINDOW if hasattr(subprocess, "CREATE_NO_WINDOW") else 0,
            )
        except (OSError, subprocess.TimeoutExpired):
            continue
        samples.append(now() - start)
    return median(samples) if samples else 0.0
