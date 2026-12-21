#!/usr/bin/env python3
"""Statistics for the benchmark harness (stdlib only).

Conventions
-----------
* ``median`` is the point estimate everywhere; dispersion is reported with
  p10/p90 and the MAD (median absolute deviation, scaled by 1.4826 so it is
  comparable to a standard deviation for normal data).
* The 95% CI of the median comes from a percentile bootstrap
  (B = 10000 resamples, fixed seed) - deterministic across runs.
* MAD-based outliers are flagged (|x - median| > 3.5 * scaled MAD) but never
  removed: the summary counts them so the reader can judge.
* The noise floor comes from A/A runs (same tool, two series). The minimum
  detectable effect (MDE) is the smallest relative change distinguishable
  from noise: ``z * sigma_robust / (median * sqrt(n))`` with z = 2.8
  (~95% confidence, ~80% power). For the difference of two samples the two
  MDEs combine as ``sqrt(mde_a^2 + mde_b^2)`` (treated as independent).
"""

from __future__ import annotations

import math
import random
from statistics import median as _median

BOOTSTRAP_B = 10000
BOOTSTRAP_SEED = 0xD16A
MAD_SCALE = 1.4826
OUTLIER_K = 3.5
MDE_Z = 2.8


def median(xs) -> float:
    return float(_median(xs))


def percentile(xs, q: float) -> float:
    """Linear-interpolated percentile, *q* in [0, 100]."""
    data = sorted(xs)
    if not data:
        raise ValueError("percentile of an empty sample")
    if len(data) == 1:
        return float(data[0])
    position = (len(data) - 1) * q / 100.0
    low = int(math.floor(position))
    high = min(low + 1, len(data) - 1)
    fraction = position - low
    return float(data[low] + (data[high] - data[low]) * fraction)


def p10(xs) -> float:
    return percentile(xs, 10)


def p90(xs) -> float:
    return percentile(xs, 90)


def mad(xs) -> float:
    """Median absolute deviation (unscaled)."""
    center = _median(xs)
    return float(_median([abs(x - center) for x in xs]))


def robust_sigma(xs) -> float:
    """MAD scaled to be a standard-deviation estimate for normal data."""
    return MAD_SCALE * mad(xs)


def bootstrap_ci_median(xs, b: int = BOOTSTRAP_B, alpha: float = 0.05, seed: int = BOOTSTRAP_SEED):
    """Percentile-bootstrap confidence interval of the median."""
    n = len(xs)
    if n == 0:
        return (float("nan"), float("nan"))
    if n == 1:
        return (float(xs[0]), float(xs[0]))
    # Keep big groups fast: the CI is not sharper for B above a few thousand.
    if n > 200:
        b = min(b, 2000)
    rng = random.Random(seed ^ n)
    medians = []
    for _ in range(b):
        sample = rng.choices(xs, k=n)
        medians.append(_median(sample))
    medians.sort()
    return (percentile(medians, 100 * alpha / 2), percentile(medians, 100 * (1 - alpha / 2)))


def flag_outliers(xs, k: float = OUTLIER_K) -> list[bool]:
    """MAD-based outlier flags, aligned with *xs* (never removes anything)."""
    if not xs:
        return []
    center = _median(xs)
    sigma = robust_sigma(xs)
    if sigma == 0:
        return [x != center for x in xs]
    return [abs(x - center) > k * sigma for x in xs]


def minimum_detectable_effect(xs, z: float = MDE_Z) -> float:
    """Relative MDE for a median estimate from sample *xs*."""
    n = len(xs)
    center = median(xs) if n else 0.0
    if n == 0 or center == 0:
        return float("nan")
    return z * robust_sigma(xs) / (abs(center) * math.sqrt(n))


def relative_difference(a, b) -> float:
    """|median(a) - median(b)| relative to their mean."""
    ma, mb = median(a), median(b)
    denominator = (abs(ma) + abs(mb)) / 2
    return abs(ma - mb) / denominator if denominator else float("nan")


def aa_noise(a, b) -> dict:
    """A/A analysis: two samples that should be identical (same tool, same data).

    Both samples are truncated to the common length; the MDE of the
    difference of their medians is ``sqrt(mde_a^2 + mde_b^2)``.
    """
    n = min(len(a), len(b))
    a = list(a[:n])
    b = list(b[:n])
    mde_a = minimum_detectable_effect(a)
    mde_b = minimum_detectable_effect(b)
    return {
        "n": n,
        "rel_diff": relative_difference(a, b),
        "mde_rel": math.hypot(mde_a, mde_b),
    }


def compare(baseline, candidate, higher_is_better: bool = True, z: float = MDE_Z) -> dict:
    """Compare *candidate* against *baseline* and flag a significant change.

    A change is significant when the bootstrap CI of the candidate lies
    entirely on the bad side of the baseline median by more than the MDE,
    i.e. when it cannot be explained by run-to-run noise.
    """
    if not baseline or not candidate:
        return {"rel_effect": float("nan"), "threshold": float("nan"), "significant": False}
    ma = median(baseline)
    mb = median(candidate)
    rel = (mb - ma) / abs(ma) if ma else float("nan")
    lo, hi = bootstrap_ci_median(candidate)
    threshold = math.hypot(minimum_detectable_effect(baseline), minimum_detectable_effect(candidate))
    if higher_is_better:
        significant = hi < ma * (1 - threshold)
    else:
        significant = lo > ma * (1 + threshold)
    return {"rel_effect": rel, "threshold": threshold, "significant": bool(significant)}


def summarize(xs) -> dict:
    """One-call summary used by the CSV writer and the selftest."""
    if not xs:
        return {"n": 0}
    lo, hi = bootstrap_ci_median(xs)
    flags = flag_outliers(xs)
    return {
        "n": len(xs),
        "median": median(xs),
        "p10": p10(xs),
        "p90": p90(xs),
        "mad": robust_sigma(xs),
        "ci_lo": lo,
        "ci_hi": hi,
        "outliers": sum(1 for flag in flags if flag),
    }
