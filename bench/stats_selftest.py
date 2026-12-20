#!/usr/bin/env python3
"""Self-test for bench/stats.py on synthetic series.

Checks: a known median, bootstrap CI coverage of the true median, A/A never
reported as a regression, MAD outlier detection, and the MDE ordering.

Run: python bench/stats_selftest.py
"""

from __future__ import annotations

import random
import sys

import stats


def normal(rng: random.Random, center: float, sigma: float, n: int) -> list[float]:
    return [rng.gauss(center, sigma) for _ in range(n)]


def test_known_median() -> None:
    assert stats.median([3, 1, 2]) == 2.0
    assert stats.median([1, 2, 3, 4]) == 2.5
    assert stats.percentile([1, 2, 3, 4, 5], 0) == 1.0
    assert stats.percentile([1, 2, 3, 4, 5], 100) == 5.0
    assert abs(stats.percentile([1, 2, 3, 4, 5], 50) - 3.0) < 1e-12
    assert stats.mad([1, 1, 1, 1, 100]) == 0.0
    print("ok: known median / percentile")


def test_ci_coverage() -> None:
    rng = random.Random(1234)
    covered = 0
    trials = 100
    for _ in range(trials):
        sample = normal(rng, 100.0, 10.0, 25)
        low, high = stats.bootstrap_ci_median(sample, b=2000)
        if low <= 100.0 <= high:
            covered += 1
    coverage = covered / trials
    assert coverage >= 0.85, f"CI coverage too low: {coverage:.2f}"
    # Determinism: same input, same seed, same interval.
    sample = normal(random.Random(7), 5.0, 1.0, 20)
    assert stats.bootstrap_ci_median(sample) == stats.bootstrap_ci_median(sample)
    print(f"ok: bootstrap CI covers the true median in {coverage:.0%} of samples (deterministic)")


def test_aa_no_regression() -> None:
    rng = random.Random(99)
    regressions = 0
    for _ in range(50):
        a = normal(rng, 100.0, 5.0, 20)
        b = normal(rng, 100.0, 5.0, 20)
        if stats.compare(a, b, higher_is_better=True)["significant"]:
            regressions += 1
        noise = stats.aa_noise(a, b)
        assert noise["rel_diff"] < 0.25, noise
    assert regressions <= 2, f"A/A produced {regressions} false regressions out of 50"
    print(f"ok: A/A produced {regressions} false regression(s) out of 50")


def test_real_regression_detected() -> None:
    rng = random.Random(5)
    a = normal(rng, 100.0, 2.0, 20)
    b = normal(rng, 60.0, 2.0, 20)
    assert stats.compare(a, b, higher_is_better=True)["significant"], "a 40% slowdown must be flagged"
    print("ok: a 40% slowdown is flagged as significant")


def test_mad_outlier() -> None:
    values = [10.0] * 20 + [1000.0]
    flags = stats.flag_outliers(values)
    assert flags[-1] is True
    assert sum(flags) == 1
    summary = stats.summarize(values)
    assert summary["outliers"] == 1 and summary["n"] == len(values)
    print("ok: MAD outlier flagged, not removed")


def test_mde_scales_with_noise() -> None:
    rng = random.Random(3)
    quiet = stats.minimum_detectable_effect(normal(rng, 100.0, 1.0, 30))
    loud = stats.minimum_detectable_effect(normal(rng, 100.0, 10.0, 30))
    assert quiet < loud
    assert stats.relative_difference([1.0, 2.0], [1.0, 2.0]) == 0.0
    print("ok: MDE grows with noise")


def main() -> int:
    tests = [
        test_known_median,
        test_ci_coverage,
        test_aa_no_regression,
        test_real_regression_detected,
        test_mad_outlier,
        test_mde_scales_with_noise,
    ]
    failed = 0
    for test in tests:
        try:
            test()
        except AssertionError as exc:
            failed += 1
            print(f"FAIL: {test.__name__}: {exc}", file=sys.stderr)
    print(f"[selftest] {len(tests) - failed}/{len(tests)} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
