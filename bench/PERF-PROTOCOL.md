# Performance protocol

How a performance change is measured and when it is accepted. This protocol
covers the codec micro-benchmarks (`digamma_codec_bench`, built from
`bench/codec_bench.cpp`) and the existing end-to-end CLI harness
(`run_bench.py`), and it is enforced by `bench/perf_gate.py` on top of the
statistics in `bench/stats.py`.

It never changes machine settings: the operator fixes the environment, the
gate only records it (`python bench/perf_gate.py env`).

## 1. Environment fixation

Record before the run and keep it identical between A and B:

- **Power**: on AC power, battery charging state unchanged.
- **Power plan**: print it with `powercfg /getactivescheme`. Use a fixed high
  performance plan for the whole measurement and do not switch plans between
  A and B. The current plan is recorded in the environment snapshot.
- **Defender**: real-time scanning adds unpredictable I/O stalls. Either add
  exclusions for the repository, build and results directories, or disable
  real-time protection for the duration (with the owner's approval) - and
  record which of the two was done. `perf_gate.py env` reads the registry state.
- **Load**: no other builds, downloads, agents or benchmarks on the machine.
  One bench per machine at a time.
- **Binary**: Release build only (`NDEBUG`; the benchmark refuses to compile
  otherwise), same compiler, same generator, same flags for A and B. Never
  compare Debug against Release.
- **Thermals**: let the machine settle after a build; the benchmark warms up
  every case before timing it, but a cold or throttled CPU still skews the
  first cases.

`python bench/perf_gate.py env --json results/env.json` writes OS, CPU, power
plan, Defender state and the git HEAD of the recorded environment.

## 2. Measurement model

`digamma_codec_bench` emits one JSON document per invocation:

- `samples_ns` - per-operation nanosecond times of every timed run (median of
  the run is the point estimate);
- `median_ns`, `min_ns`, `p10_ns`, `p90_ns`, `mad_ns` - summary of the samples;
- `mb_per_s` - `unit_bytes / median_ns * 1000` (MB = 10^6 bytes, always over
  the logical input size);
- `outliers` - MAD-based flags (`|x - median| > 3.5 * 1.4826 * MAD`); they are
  **reported, never removed** from the statistics.

A digest of every case's output is checked on every run, so the optimiser
cannot delete the measured work; a mismatch exits with code 2.

`DIGAMMA_BENCH_FILTER` selects cases by comma-separated substrings,
`DIGAMMA_BENCH_RUNS` sets the number of timed samples, and
`DIGAMMA_BENCH_JSON=1` prints JSON (`DIGAMMA_BENCH_JSON=<path>` writes it to a
file while the table stays on stdout).

## 3. A/B alternation

Never compare two unpaired runs for a PR decision: CPU frequency, background
load and thermal drift move the median by more than the effects we care about.

`perf_gate.py ab` runs A and B alternately, flips the order every round
(A/B, B/A, A/B, ...), takes the median of each round, and pairs the rounds.
For every case it evaluates `ratio = B / A` (relative time; above 1 means B is
slower) with the median and MDE of the ratio series. Pairing cancels the drift
both sides see.

## 4. A/A control

Before trusting any A/B result, run the same binary as both sides:

```powershell
python bench/perf_gate.py ab --aa --a build/bin/Release/digamma_codec_bench.exe --rounds 12 --runs 5
```

Every case must have `|median ratio - 1| <= MDE` (or `<= --budget` when a
fixed budget is enforced). A failing A/A means the machine cannot resolve the
target effect: do not trust the A/B, reduce noise and repeat.

## 5. MDE and acceptance thresholds

The MDE is `z * sigma_robust / (median * sqrt(n))` with `z = 2.8` (about 95%
confidence, 80% power); for a difference of two samples the MDEs combine as
`sqrt(mde_a^2 + mde_b^2)` (`bench/stats.py`).

Thresholds agreed with zone A:

| Class | Minimum gain | Maximum MDE |
|---|---|---|
| micro (codec bench) | >= 3% | <= 1.5% |
| end-to-end (CLI harness) | >= 5% | <= 2.5% |

Rules:

- **Regression blocks the PR** when the 95% bootstrap CI of the candidate
  median lies entirely above the baseline median by more than the combined
  MDE (`CI_lo > baseline * (1 + MDE)` for time; symmetrically below for
  throughput).
- **A gain is accepted** only when it reaches the minimum gain *and* the MDE
  is inside the budget *and* the candidate CI does not overlap the baseline
  median. A smaller or noisier gain is reported as "not proven", never as a win.
- **Outliers** are flagged by the MAD rule and kept in every aggregate.

The profiles are `--kind micro` (default) and `--kind end-to-end`; the limits
can be overridden with `--min-gain`/`--max-mde` for a specific experiment.

## 6. Ratio gate

DGLZ2 must not be worse than DGLZ1 max by more than **0.1%**. The mandatory
check is the shipped auto configuration, per corpus; `--check-max` also checks
the forced-max preset and `--aggregate` compares the summed compressed sizes
instead of each corpus:

```powershell
build\bin\Release\digamma_dglz2_test.exe > results\ratio.log
python bench/perf_gate.py ratio --log results\ratio.log
python bench/perf_gate.py ratio --log results\ratio.log --check-max --aggregate
```

The gate parses the `[ratio]` lines (`corpus v1max v2max v2auto gain%`) and
fails on a corpus where `v2auto / v1max - 1 > 0.001` (and, with `--check-max`,
`v2max / v1max - 1 > 0.001`). It is a ratio gate: it never looks at speed.

Current baseline (2026-12-21, this machine): auto is within 0.1% on 14 of 16
corpora; `text_5000` is +0.14% and `text_256k` +0.13% (5 bytes each), while the
aggregate auto is about 0.4% *better* than DGLZ1 max. The forced-max preset is
much worse on small blocks (up to +55%) because it pays for REP/LIT tables that
small blocks cannot amortise - that is why it is not the default check.

## 7. Commands

```powershell
# Build (Release-only target; in a multi-config build it is excluded from the
# default build and requested explicitly).
cmake -S . -B build -G "Visual Studio 18 2026" -A x64 -DDIGAMMA_WITH_CUDA=OFF -DDIGAMMA_BUILD_TESTS=ON
cmake --build build --config Release --target digamma_codec_bench --parallel 4

# One run, table + JSON.
build\bin\Release\digamma_codec_bench.exe
$env:DIGAMMA_BENCH_JSON='1'; build\bin\Release\digamma_codec_bench.exe

# Environment, A/A, A/B, ratio gate.
python bench/perf_gate.py env
python bench/perf_gate.py ab --aa --a build\bin\Release\digamma_codec_bench.exe --rounds 12 --runs 5
python bench/perf_gate.py ab --a old\digamma_codec_bench.exe --b build\bin\Release\digamma_codec_bench.exe --rounds 12 --runs 5
python bench/perf_gate.py compare --baseline old.json --candidate new.json --kind micro --require-gain
python bench/perf_gate.py ratio --log results\ratio.log

# Statistics self-test (includes the perf gate on synthetic series).
python bench/stats_selftest.py
```

Exit codes of `perf_gate.py`: `0` pass, `1` gate failure, `2` bad input.

## 8. CI wiring

A performance PR stores artifacts under `bench/results/<name>/`:

- `env.json` (environment snapshot),
- the A/A verdict JSON and the A/B verdict JSON,
- the raw per-round bench JSONs (`ab` writes them next to the verdict),
- `ratio.log` plus the ratio verdict when the ratio changed.

A gate job runs `ab --aa` first and only then the A/B comparison, then
`compare --require-gain` for the changed cases and `ratio` when the codec
ratio is affected. Any blocked regression, failed A/A or failed ratio gate
fails the job.

## 9. Known limitations

- The default development machine is a shared desktop: unpaired medians move
  by tens of percent. Pairing plus a fixed environment is what makes 1.5%
  MDE achievable at all; on a busy machine even the paired MDE can stay above
  the budget and the honest verdict is then "not proven".
- Power plan and Defender capture are Windows-only; on other systems the
  snapshot reports `null`/`unknown`.
- The digest samples the output (bounded number of bytes) to stay cheap: it
  proves the work happened and the shape is right, not that every output byte
  is correct - correctness stays with the unit tests.
