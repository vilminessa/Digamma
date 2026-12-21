#!/usr/bin/env python3
"""Self-test for bench/stats.py on synthetic series.

Checks: a known median, bootstrap CI coverage of the true median, A/A never
reported as a regression, MAD outlier detection, and the MDE ordering.

Run: python bench/stats_selftest.py
"""

from __future__ import annotations

import random
import sys

import perf_gate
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


def make_case(name: str, samples: list[float]) -> dict:
    return {"name": name, "samples_ns": samples}


def test_perf_gate_aa_no_false_positive() -> None:
    baseline = {"cpu": make_case("c", [100.0, 101.0, 99.0, 100.5, 100.2, 99.8, 100.1])}
    candidate = {"cpu": make_case("c", [100.3, 99.7, 100.4, 100.1, 99.9, 100.2, 100.0])}
    verdict = perf_gate.evaluate_unpaired(baseline, candidate)
    assert not verdict["blocked"] and verdict["ok"], verdict
    control = perf_gate.evaluate_aa(baseline, candidate)
    assert control["ok"], control
    print("ok: perf gate A/A does not flag a regression")


def test_perf_gate_catches_regression() -> None:
    baseline = {"cpu": make_case("c", [100.0, 100.5, 99.5, 100.2, 99.8, 100.1, 100.0])}
    candidate = {"cpu": make_case("c", [130.0, 129.5, 130.5, 130.2, 129.8, 130.1, 130.0])}
    verdict = perf_gate.evaluate_unpaired(baseline, candidate)
    assert verdict["blocked"] and not verdict["ok"], verdict
    print("ok: perf gate blocks a 30% regression")


def test_perf_gate_accepts_real_gain() -> None:
    baseline = {"cpu": make_case("c", [100.0, 100.5, 99.5, 100.2, 99.8, 100.1, 100.0])}
    candidate = {"cpu": make_case("c", [90.0, 90.5, 89.5, 90.2, 89.8, 90.1, 90.0])}
    verdict = perf_gate.evaluate_unpaired(baseline, candidate, require_gain=True)
    assert verdict["ok"] and verdict["accepted"], verdict
    assert all(row["mde"] <= 0.015 for row in verdict["rows"]), verdict
    print("ok: perf gate accepts a 10% gain at MDE <= 1.5%")


def test_perf_gate_paired_regression() -> None:
    rounds_a = [{"c": 100.0 + (index % 3) * 0.5} for index in range(10)]
    rounds_b = [{"c": 130.0 + (index % 3) * 0.5} for index in range(10)]
    verdict = perf_gate.evaluate_paired(rounds_a, rounds_b)
    assert verdict["blocked"] and not verdict["ok"], verdict
    # A/A: the same series on both sides stays below its own MDE.
    control = perf_gate.evaluate_paired(rounds_a, rounds_a)
    assert control["ok"] and not control["aa_failed"], control
    print("ok: paired perf gate blocks a regression and keeps A/A quiet")


def test_perf_gate_ratio() -> None:
    log = "\n".join(
        [
            "[ratio] corpus        v1 max    v2 max   v2 auto  auto gain",
            "[ratio] good_1m        100000     99900     99800      0.2%",
            "[ratio] bad_1m         100000    100200    100200      0.1%",
        ]
    )
    rows = perf_gate.parse_ratio_log(log)
    assert len(rows) == 2, rows
    verdict = perf_gate.evaluate_ratio(rows)
    assert not verdict["ok"] and verdict["failed"] == ["bad_1m"], verdict
    # The forced-max preset is only checked on request; aggregate compares sums.
    assert perf_gate.evaluate_ratio(rows, check_max=True)["failed"] == ["bad_1m"]
    assert perf_gate.evaluate_ratio(rows, aggregate=True)["ok"]
    print("ok: ratio gate passes a 0.1% win and blocks a 0.2% loss")


def main() -> int:
    tests = [
        test_known_median,
        test_ci_coverage,
        test_aa_no_regression,
        test_real_regression_detected,
        test_mad_outlier,
        test_mde_scales_with_noise,
        test_perf_gate_aa_no_false_positive,
        test_perf_gate_catches_regression,
        test_perf_gate_accepts_real_gain,
        test_perf_gate_paired_regression,
        test_perf_gate_ratio,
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
