# bench - benchmark harness

A small, dependency-free (Python standard library only) harness that measures
the Digamma CLI (`dgm`) against other compressors on deterministic corpora.
One raw CSV row is one trial: **compress -> test -> decompress -> SHA-256
check**. Every aggregate in the summary is recomputed from raw rows.

The harness only measures and records: it never changes machine settings.
Power plan and Defender real-time status are read (when readable) into
`meta.json` for context.

## Layout

```text
bench/
  corpora.json          corpus manifest: definitions + per-file size/SHA-256
  matrix.json           tool command templates and tier definitions
  gen_corpora.py        deterministic corpus generation and verification
  run_bench.py          the single entry point
  tools.py              tool adapters (dgm, gzip, zstd, 7z)
  timer.py              QPC-backed wall timer, spawn-overhead measurement
  memwatch.py           peak RSS via PSAPI (Windows)
  stats.py              median, p10/p90, MAD, bootstrap CI, A/A noise, MDE
  results.py            raw/summary CSV, meta JSON, run lock
  report.py             report.md and Pareto table
  stats_selftest.py     synthetic-data self-test of stats.py
  corpus/               generated corpora (gitignored)
  results/              benchmark output (gitignored)
  tmp/                  per-trial scratch space (gitignored)
```

## Requirements

- Python 3.10+ (3.14 is what CI/developers use).
- A built `dgm` (see the top-level README; on Windows the `msvc-release`
  preset is what benchmarks should use).
- Windows for peak-RSS numbers (PSAPI). Everything else is portable.
- Optional: `gzip`, `zstd`, `7z` on `PATH`; missing tools are recorded as
  `status=skipped`, never as errors.

## Quick start

```powershell
cmake --preset msvc-release
cmake --build --preset msvc-release

python bench/gen_corpora.py
python bench/run_bench.py --tier smoke --dgm build/msvc-release/bin/dgm.exe
```

Outputs land in `bench/results/smoke/`: `raw.csv`, `summary.csv`,
`pareto.csv`, `meta.json`, `report.md`.

## Tiers

Tiers are defined in `matrix.json`:

| Tier  | Corpora                                        | Tools                              | warmup | runs | max runs |
|-------|------------------------------------------------|------------------------------------|--------|------|----------|
| smoke | zeros-8m, rand-8m, text-repo                    | dgm-fast, dgm-max, gzip            | 1      | 1    | 1        |
| quick | smoke + repo-src, small-files                   | smoke + dgm-store, zstd, 7z        | 1      | 3    | 8        |

`quick` extends the number of rounds adaptively: after `runs` rounds, a tool
configuration keeps running (up to `max_runs`) while the relative half-width
of the bootstrap CI of its median ratio exceeds `target_rel_ci` (0.05).

## Command line

```text
python bench/run_bench.py [options]

--tier smoke|quick     tier from matrix.json (default: smoke)
--dgm PATH             dgm executable (default: dgm from PATH)
--tools a,b            comma-separated tool names; replaces the tier selection
--corpora a,b          comma-separated corpus names; replaces the tier selection
--estimate             print a time estimate for the tier and exit
--resume               keep raw.csv and skip trials that are already recorded
--noise                A/A mode: every trial runs twice (series A and B)
--runs N               override the tier's minimum number of rounds
--max-runs N           override the tier's maximum number of rounds
--results-dir PATH     results directory (default: bench/results/<tier>)
--seed N               shuffle seed (default: 36714)
--inject-fault MODE    testing only: corrupt-archive breaks the first trial
--verbose
```

## Protocol

For every selected corpus file, tool and round:

1. A fresh process compresses the file into a fresh archive
   (`bench/tmp/<run_id>/...`; scratch directories are removed between runs).
2. The archive is checked with the tool's `test` command (`dgm t`,
   `gzip -t`, ...). Digamma additionally has to produce a readable archive.
3. The archive is decompressed into a fresh output directory.
4. Every extracted file is hashed and compared with the input tree's
   SHA-256 (path and content). Exactly one file with the input's name and
   hash is expected for a file input.

A trial is `ok` only when all gates pass. On failure the row stays in
`raw.csv` with `status=verify_fail` (archive created but test/extract/verify
failed) or `status=error` (compression failed), is excluded from the summary,
keeps its scratch directory for inspection, and makes the harness exit
non-zero.

Rounds are shuffled with a fixed seed; a warmup round runs the whole matrix
once before the recorded rounds and is never written to `raw.csv`.

## Metrics and units

| Column | Meaning |
|---|---|
| `orig_bytes` | input size, bytes |
| `comp_bytes` | archive size, bytes |
| `ratio` | `orig_bytes / comp_bytes` (higher is better) |
| `compress_s`, `decompress_s`, `test_s`, `verify_s`, `total_s` | wall time of each step, seconds |
| `compress_mbps`, `decompress_mbps` | `orig_bytes / 1e6 / seconds` - MB = 10^6 bytes, always over the **original** size |
| `*_peak_rss_mib` | peak working set of the child process, MiB |
| `spawn_overhead_s` | median `--version` launch cost for that executable |

Timing is `time.perf_counter` (QueryPerformanceCounter on Windows), covering
process creation through exit. Spawn overhead is measured once per executable
(20 launches) so startup cost can be judged separately from codec cost - it
dominates for tiny files.

## Statistics and validity

Rows are first aggregated per round: for one (corpus, tool, config, round)
the ratio is `sum(orig) / sum(comp)` over the corpus files and the speeds are
`sum(orig) / sum(time)`. The summary then reports, per (corpus, tool, config):

- median, p10/p90 and MAD over rounds;
- 95% percentile-bootstrap CI of the median (B = 10000, fixed seed);
- MAD-based outliers (`|x - median| > 3.5 * 1.4826 * MAD`), counted but never
  removed;
- counts of `verify_fail` / `error` rows.

`report.md` has a validity section with the number of rows, rejected rows and
skipped tools. `--noise` adds `noise.csv`: the same command measured as series
A and B, giving the relative noise floor and the minimum detectable effect
(MDE = `2.8 * sigma_robust / (median * sqrt(n))`).

## Results and resume

Everything lives under `bench/results/<tier>/`. `raw.csv` is append-only and
flushed per trial; `summary.csv`, `pareto.csv`, `noise.csv`, `meta.json` and
`report.md` are rewritten atomically after every run. A `.lock` file prevents
two concurrent runs in the same directory (stale locks of dead processes are
reclaimed).

With `--resume` an existing `raw.csv` is kept and trials whose
(tier, corpus, file, tool, config, round, series) key is already present are
skipped - useful after an interruption, or to add tools to a finished run.
Without `--resume` the raw file is truncated.

## Adding a corpus

1. Add an entry to `corpora.json` (or to `DEFAULT_CORPORA` in
   `gen_corpora.py`) with a `name`, a `generator` and `params`.
2. Available generators: `zeros`, `prng`, `repo_sources`, `markdown_concat`,
   `small_files`, `copy_tree` (local corpus: `{"source": "path/to/dir"}`).
3. Reference the corpus from a tier in `matrix.json` and run
   `python bench/gen_corpora.py`.

Generation is deterministic; `corpora.json` receives the SHA-256 of every
file. `python bench/gen_corpora.py --check` verifies the files on disk, and
`run_bench.py` refuses to run against stale corpora. Repository-derived
corpora (`repo-src`, `text-repo`) follow the working tree, so regenerate
them after source changes.

## Adding a tool

Add an entry to the `tools` list in `matrix.json`:

```json
{
  "name": "brotli",
  "kind": "external",
  "executable": "brotli",
  "archive_suffix": ".br",
  "config": "-q 9",
  "templates": {
    "compress":   ["brotli", "-q", "9", "-f", "-o", "{archive}", "{input}"],
    "decompress": ["brotli", "-d", "-f", "-o", "{out}", "{archive}"],
    "test":       ["brotli", "-t", "{archive}"],
    "version":    ["brotli", "--version"]
  }
}
```

Placeholders: `{dgm}`, `{input}`, `{archive}`, `{outdir}`, `{out}`,
`{level}`. A literal `>` token redirects stdout to the next path (used by
gzip). `test` may be omitted. If `executable` is not found on `PATH` the tool
is recorded as skipped.

## Notes and limitations

- `dgm add` does not accept `-y`/`--overwrite` in v1, so the compress
  template omits it; every trial uses a fresh archive path anyway.
- Peak RSS is the child process only (no grandchildren), Windows only.
- The summary aggregates per round, not per file, so `n` is the number of
  rounds, not the number of trials.
- Per-round medians for a 2-round sample collapse to the midpoint (a known
  bootstrap property of the median); use `runs >= 3` for meaningful CIs.
- No GPU metrics and no JSON output yet.
