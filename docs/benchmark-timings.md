# Core benchmark timings, 2026-12-17

This document records **full comparison** costs. For daily development, use the [quick commands and reference machine](../bench/baselines/README.md).

- **Wall time includes both sides** of one comparison, including process startup and synthetic data generation.
- Builds, tests, and single-launch estimates are separate.
- The [full comparison budget](../AGENTS.md#benchmarks) is 120 seconds per comparison.

Running all 13 comparisons sequentially with the shorter packed run would take **13 min to 13 min 18 s**. This sum counts each comparison once. The range reflects two measurements of the header treemap.

## What to run

Use the [setup and commands by code area](agent-tooling.md#recommended-commands-per-code-area). The table below lists each benchmark and its identifying options. `-n` counts fresh launches **per side**. The extra file-list rows cover metadata filters and sort keys that the default filter and sort commands skip.

| Changed code | Benchmark | -n | Wall time |
|---|---|---:|---:|
| Scanner workers, work queue, filesystem | `scandirs /usr 8`, scan phase, warm cache | 40 | 8.7 s |
| Scanner propagation | `graphbench --only propagate` | 20 | 31.7 s |
| Entry layout, entry store, name store | `graphbench --only cold,walk` | 10 | 59.7 s |
| Packed treemap | `graphbench --only packed` | 5 | **Timed out at 120 s** (estimated 161 s) |
| Packed treemap, shorter run | `graphbench --only packed --reps 3` | 5 | 68.0 s |
| Header treemap | `graphbench --only header` | 10 | 37.5–55.6 s |
| Flame graph | `graphbench --only flame` | 20 | 31.6 s |
| File index | `filelistbench --only index` | 10 | 74.8 s |
| Path filtering and matching | `filelistbench --only filter` | 5 | 75.1 s |
| Category, type, modified date, and combined filters | `filelistbench --only meta` | 5 | 41.6 s |
| Ranking and best matches | `filelistbench --rank --only filter --query a --query .iso --query qx` | 10 | 115.4 s |
| Sort by size, modified time, links, or name | `filelistbench --only sort` | 3 | 115.6 s |
| Folder sort, including size-ordered input and sparse hits | Add `--sort-keys folder` to sort | 3 | 70.5 s |
| Owner, group, and permissions sorts | Add `--sort-keys owner,group,perms` to sort | 3 | 49.4 s |

- All file-list comparisons above use `--checks on`.
- All file-list comparisons except index also use `--reps 3`.
- All sort comparisons also use `--no-std-sort`.
- The shorter packed treemap run keeps five launches per side and reduces repetitions per launch from seven to three. No run tested its sensitivity to a 5% change.

| When a change spans multiple rows | Combined time |
|---|---:|
| Entry or store layout plus index, when the index reads the changed fields | 134.5 s |
| Shared treemap code, using the shorter packed run plus header | 105.5–123.6 s |
| Path matching plus ranking | 190.5 s |
| All eight sort keys, across three comparisons | 235.5 s |

## Cancellation checks

For changes to cancellation polling, use `--checks both` on the affected file-list benchmark. The estimates below use one timed launch per command and exclude the separate latency check.

| Benchmark with checks both on and off | Estimated comparison |
|---|---:|
| Index | 103 s |
| Path filtering | 116 s |
| Ranking and best matches | 180 s |
| Default sort keys | 196 s |

If the estimate exceeds 120 seconds, run `--checks on` and `--checks off` as separate comparisons. If a comparison still exceeds 120 seconds, split it by sort key or query. Also run `timeout 60 build/filelistbench --only latency` once on the changed build. That latency run took **18.1 s**.

## Measurement notes

- **Build and baseline**: all measurements used Release builds on a Ryzen 7 7800X3D with GCC 16.2.1. The baseline from `bench/buildbase.sh 45e19ec71e78` and the working tree produced byte-identical benchmark executables. These timings measure comparison cost only. They provide no evidence of a change in core performance.
- **Pinning and dataset**: each measurement ran `bench/abcompare.sh` serially. Runs used CPU 6 for graphs and CPUs 0–7 for scan and file list. The scan covered 231,117 files and 33,251 directories. Graphs used the default `--entries 4194304` target. File-list runs used 10 million files and 1 million directories.
- **Estimates**: each estimate timed one pinned baseline launch with `timeout 60` and multiplied that time by twice the launch count.
- **Correctness and noise**: graph checksums, scan counts, and file-list index sizes agreed across completed comparisons. Reported row and hit counts also agreed. On identical binaries, the harness flagged two metrics. One was the ascending modified-time sort with 8 threads (+4.4%). The other was the propagation setup in the header repeat (+71.4%). Treat isolated flags with caution. The dedicated propagation comparison showed a 0.8% difference.
- **Coverage gaps**: no dedicated benchmark covers histogram construction or UI rendering. For UI changes that affect graph construction, use the matching graph row.
