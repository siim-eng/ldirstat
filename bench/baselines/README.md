# Core performance baseline

Use the [benchmark policy](../../AGENTS.md#benchmarks) to choose between skipping, a quick check and a full comparison.
The reference values are timings of individual operations. The [comparison inventory](../../docs/benchmark-timings.md)
measures how long the entire benchmark suite takes to run.

## Quick checks

From the repository root, use an up-to-date Release build with sanitizers off. Keep other heavy work
idle and run only the affected rows, one at a time. Compare the printed median for the same section,
metric and thread count with the corresponding TSV. The scanner uses the median of five scan times.
The quick commands reduce repetitions while keeping input sizes and CPU affinity fixed.

| Change | Section | Command |
|---|---|---|
| Scan workers, queue, filesystem | scan | `for i in {1..5}; do taskset -c 0-7 build/scandirs /usr 8; done` |
| Propagation | propagate | `taskset -c 6 build/graphbench --only propagate` |
| Entry or store layout | cold,walk | `taskset -c 6 build/graphbench --only cold,walk --reps 3` |
| Packed treemap | packed | `taskset -c 6 build/graphbench --only packed --reps 3` |
| Header treemap | header | `taskset -c 6 build/graphbench --only header --reps 3` |
| Flame graph | flame | `taskset -c 6 build/graphbench --only flame --reps 3` |
| File index | index | `taskset -c 0-7 build/filelistbench --only index --reps 3` |
| Path filtering and matching | filter | `taskset -c 0-7 build/filelistbench --only filter --reps 1` |
| Category, type and modified date filters | meta | `taskset -c 0-7 build/filelistbench --only meta --reps 1` |
| Ranking and best matches | rank | `taskset -c 0-7 build/filelistbench --rank --only filter --reps 1 --query a --query .iso --query qx` |
| Size, modified time, links, name | sort | `taskset -c 0-7 build/filelistbench --only sort --no-std-sort --reps 1` |
| Folder sorting | folder | `taskset -c 0-7 build/filelistbench --only sort --no-std-sort --reps 1 --sort-keys folder` |
| Owner, group, permissions | attrs | `taskset -c 0-7 build/filelistbench --only sort --no-std-sort --reps 1 --sort-keys owner,group,perms` |
| Saving and loading scans | 5m | `taskset -c 0-7 build/savedscanbench --reps 3` |
| Saving and loading scans | usr | `taskset -c 0-7 build/savedscanbench --scan /usr` |

- Shared treemap changes use both treemap rows. For store layout changes, include consumers that read the changed fields.
- For a single sort key, narrow the relevant row with `--sort-keys`. Shared sorting changes use all three sort rows.
- For changes to cancellation polling, also run `timeout 60 build/filelistbench --only latency` once.
  Compare medians, maxima and cancellation counts with [latency.txt](latency.txt) by eye. This separate
  check took 18.1 seconds.
- The filter command measures path matching. Parsing, filename-only mode, histogram construction and
  UI rendering lack dedicated timings. Report coverage gaps when relevant.

## Interpreting results

1. Check the [system and workload](#reference-system) first. If they differ materially, treat the stored
   values as context only. Use a same-machine comparison when a performance decision is needed.
2. Check graph hashes, node counts, file counts, row counts and name hits where available. Investigate
   differences before interpreting speed. A changed `/usr` tree can invalidate the scan comparison.
   A dash means the metric has no separate check. Sorting correctness still depends on tests.
3. Calculate slowdown as `100 × (current / reference − 1)`. Use the scan phase in
   [scandirs.tsv](scandirs.tsv) and the medians in [filelistbench.tsv](filelistbench.tsv)
   in milliseconds. [graphbench.tsv](graphbench.tsv) uses microseconds.
   [savedscanbench.tsv](savedscanbench.tsv) names the unit of each metric. Only compare propagation
   in its dedicated run. Ignore timing verdicts below 5 ms for file-list metrics and 1 µs for graphs.
4. Accept improvements and slowdowns below 10%. At 10–20%, repeat the affected quick check once.
   If the slowdown persists, or the first result exceeds 20%, investigate with a targeted
   [full comparison](../../docs/agent-tooling.md#recommended-commands-per-code-area). Report a confirmed
   slowdown above 15% with the affected metric and tradeoff. An inconclusive run is not confirmation.

A quick check screens for large regressions. One repetition can be noisy, particularly for threaded
filters and ranking. Use the full comparison for performance claims.

## Reference system

Measured on 2026-12-17 at revision `45e19ec71e78`.

| Component | Configuration |
|---|---|
| CPU | AMD Ryzen 7 7800X3D, 8 cores / 16 threads, 96 MiB L3, boost enabled |
| CPU policy | `amd-pstate-epp`, `powersave`, `balance_performance` |
| Affinity | Graphs on CPU 6, scanner and file list on CPUs 0–7 (one thread per core), latency unpinned |
| Memory | 30 GiB available to Linux, transparent huge pages `always`, defrag `madvise` |
| System | openSUSE Tumbleweed x86-64, Linux 7.2.9-1-default, ext4 for `/usr`, XFS for the checkout |
| Build | GCC 16.2.1, CMake 4.4.4, Ninja 1.13.2, Release `-O3 -DNDEBUG`, no sanitizers |
| Scanner | Warm-cache `/usr`, 8 workers, 33,251 directories and 231,117 files |
| Graphs | Seed 42, target 4,194,304 entries, default 16 workers |
| File list | Seed 42, 10 million files, 1 million directories, 8 requested threads, cancel interval 64 |

### Saved scans

The values in [savedscanbench.tsv](savedscanbench.tsv) were measured on 2026-12-29 on the same machine, with Linux
7.3.9-1-default and the system's zlib 1.3.1. The code was revision `2b771ff1b4d8` plus the benchmark itself.

- `5m` is a synthetic tree with 5 million entries and 447 MB of JSON. `usr` is a live scan of `/usr` with 26 MB of JSON.
- The file is in memory, so the times contain no disk access and no disk sync.
- Every repetition runs in a new process. "Extra" memory is the peak above the level before the operation. For a load,
  the pages of the loaded tree (395 MiB for `5m`) are not included.

These limits apply on this machine:

| | Save | Load |
|---|---|---|
| Time, `5m` | 900 ms | 1,250 ms, also for a file made by `gzip` |
| Time, `usr` | 50 ms | 60 ms |
| Extra memory, `5m` | 48 MiB | 40 MiB |

To check a file of another program, run `build/savedscanbench --file PATH`. The `5m` file, compressed again with
`gzip -6`, loaded in 673 ms.

## How the baseline was calculated

The [December inventory](../../docs/benchmark-timings.md) compared byte-identical executables.
Each TSV value is the median of the per-launch medians pooled across both sides, averaging the two
middle values for an even count. The launch column gives the total number of samples for that metric.
Both completed header comparisons are included. Packed uses the completed three-repetition comparison.
Other graph builds used seven repetitions. Propagation and scan each ran once per process.
The file index used five repetitions and the other file-list rows used three. Latency is the raw output
of one run. The shorter quick commands have not been independently calibrated.
The saved scan values are the medians of the per-launch medians of the quick commands above.

Refresh the affected references after an accepted performance change or a material change to the
machine, toolchain or workload. Use repeated launches of the accepted build with the same inputs,
record the revision and system, and verify checks before replacing values. Keep results from different
binaries separate when measuring an actual code change.
