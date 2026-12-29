# Verification tooling for agents: measurements and reasoning

This document provides the evidence behind the **Verification** rules in [`AGENTS.md`](../AGENTS.md). It records how long each check takes and how noisy each benchmark is. It also shows which benchmark command can detect a ~5 % slowdown within the 2-minute comparison budget.

The timings below come from the machine listed in the next section on 2026-12-03. Commit `9be0409` records the measurements and benchmark harness. Its parent `822e825` has the same application and test sources. The original measurements do not identify a checkout for each run.

## Machine

| Component | Configuration |
|---|---|
| CPU | AMD Ryzen 7 7800X3D, 8 cores / 16 threads, 96 MiB L3 (V-Cache), boost on |
| Frequency control | `amd-pstate-epp` active, governor `powersave`, EPP `balance_performance` |
| SMT layout | CPUs 0-7 are one thread per core. CPUs 8-15 are their SMT siblings. |
| Pinning used | Single-threaded (`graphbench`): CPU 6 (the `graphbench.sh` default). Multithreaded (`filelistbench`, `scandirs`): CPUs 0-7. |
| Memory | 30 GiB, THP `enabled=always`, `defrag=madvise` |
| OS and toolchain | openSUSE Tumbleweed, kernel 7.2.9, GCC 16.2.1, clang-format and clang-tidy 23.1.2, cppcheck 2.22.0, CMake 4.4.4, Ninja 1.13.2 |
| Filesystems | `/usr` ext4, `/home` xfs, `/tmp` tmpfs |

The desktop session stayed open during the measurements, with no isolated cores and no fixed clocks. Agents work in that same environment day to day, so the noise numbers include it.

## 1. Checks other than benchmarks

### Timings

This table lists the timed operations. CTest commands without a directory ran inside their build directory. Use the root-relative commands in [AGENTS.md](../AGENTS.md#verification) when you check a change.

| Tool | Measured operation | Wall time | Notes |
|---|---|---|---|
| Format check | `scripts/format.sh --check` | 0.3 s | 85 files |
| Format (fix) | `scripts/format.sh` | 0.3 s | |
| Build, nothing changed | `scripts/build.sh` | 0.1 s | |
| Build, clean Release | `cmake -B … -DCMAKE_BUILD_TYPE=Release && cmake --build …` | 25.3 s | 16 parallel jobs |
| Build, clean Debug | `scripts/buildd.sh` into an empty dir | 14.1 s | |
| Build, one file touched | `src/core/packedtreemap.cpp` | 0.6 s | |
| | `src/core/scanner.cpp` | 1.5 s | |
| | `src/ui/mainwindow.cpp` | 3.1 s | |
| | `src/core/filelist/filequeryrunner.cpp` | 10.6 s | Also relinks every bench and test. |
| | `src/core/direntrystore.h` | 24.8 s | Header included everywhere forces a full rebuild. |
| Tests, Release | `ctest --test-dir build` | 9.9 s | `filelist_tests` takes 9.2 s. `-j16` does not help (9.4 s). |
| Tests, Debug | `ctest --test-dir buildd` | 91.6 s | `filelist_tests` takes 90.9 s. `-j16` takes 89.3 s. |
| clang-tidy, all of `src/` | `scripts/tidy.sh` | 156 s | Serial |
| clang-tidy, all, parallel | `run-clang-tidy -p build -quiet -j 16 -config-file=.clang-tidy 'src/.*\.cpp$'` | 76 s | Bounded by the slowest file. |
| clang-tidy, one file | `clang-tidy -p build --config-file=.clang-tidy --quiet src/core/filelist/filequeryrunner.cpp` | 67.6 s | `clang-analyzer-*` takes 65 s. Without the analyzer, it takes 2.0 s. |
| | `… src/ui/mainwindow.cpp` | 8.8 s | |
| | `… src/core/scanner.cpp` | 3.4 s | |
| | `… src/core/packedtreemap.cpp` | 0.7 s | |
| cppcheck, `src/` | `scripts/cppcheck.sh` | 0.1-1.1 s warm, 2.9 s cold | Cache lives in `build/cppcheck-src`. Cold run with `-j16` takes 0.6 s. |
| cppcheck, everything | `scripts/cppcheck.sh --all` | 11.7 s | Includes `tests/` (doctest) and `bench/`. |
| cppcheck during build | `-DENABLE_CPPCHECK=ON`, clean build | 28.0 s | Adds 2.7 s to a plain clean build. One-file rebuild stays at 10.5 s. |
| ASan | `-DLDIRSTAT_SANITIZE=address`: clean build / `ctest -j16` | 14.6 s / 261 s | `filelist_tests` takes 260.6 s. Every other test takes < 1 s. |
| UBSan | `-DLDIRSTAT_SANITIZE=undefined`: clean build / `ctest -j16` | 17.4 s / 132 s | `filelist_tests` takes 132.0 s. |
| ASan + UBSan | `-DLDIRSTAT_SANITIZE=address,undefined`: clean build / `ctest -j16` | 22.1 s / 321 s | `filelist_tests` takes 320.7 s. `ctest -j16 -E filelist_tests` takes 0.7 s. |
| TSan | `-DLDIRSTAT_SANITIZE=thread`: clean build / `ctest -j16` | 13.1 s / 629 s | `filelist_tests` takes 629.1 s. |
| TSan, targeted | `scanner_tests` + `dirworkqueue_tests` | 1.3 s | |
| | `filelist_tests -tc='cancellation*'` | 42 s | Cancellation cases selected by the wildcard. |

Sanitizer builds match the comment in `CMakeLists.txt`. They omit `CMAKE_BUILD_TYPE`, which keeps `-O0` and assertions on. Put each sanitizer build in its own directory (for example `build-asan/`), never in `build/`. Sanitizer builds omit `direntrystore_tests_allocation_failure`, so those runs execute 9 tests.

The table below lists `filelist_tests` timings by test case. Select cases with `-tc='<prefix>*'`, for example `-tc='sort*'`.

| Test case | Release | ASan + UBSan | TSan |
|---|---|---|---|
| `ranking: off returns today's rows … on matches the same rows in every order` | 2.9 s | 102 s | 194 s |
| `filter: matches brute force and is identical with 1 and N threads` | 1.3 s | 79 s | 150 s |
| `sort: multi-block merge sort matches a reference …` | 1.5 s | 46 s | 98 s |
| `strip: selectStrip orders by (tier, sort column, row) …` | 1.5 s | 42 s | 80 s |
| `ranking: classifyFileRow and the runner's tiers match a brute-force classification …` | 0.6 s | 34 s | 64 s |
| `cancellation: a ticket bumped partway stops a large filter and a large sort` | 1.4 s | 17 s | 37 s |
| `cancellation: a ticket bumped before the start stops every phase at once` | 0.07 s | 3.0 s | 5.5 s |
| `index: ranges on a random deep tree, including a nested root` | 0.03 s | 0.5 s | 0.9 s |
| everything else | < 0.01 s | < 0.1 s | < 0.1 s |

### Static analysis observations on 2026-12-03

- The clang-tidy 23 cleanup in commit `5cfe70c` produced a clean run of `scripts/tidy.sh`. It disabled `bugprone-signed-bitwise`, fixed other findings, and documented the remaining exceptions with `NOLINT`.
- The measurement report in `9be0409` recorded six cppcheck findings in `src/`. They were four `uninitMemberVarNoCtor` diagnostics for `EntryStat` in `scanner.cpp` and two `const` suggestions. The `--all` run also covered findings in `tests/` and `bench/`. Compare diagnostics by check, location, and cause. Totals alone can hide a new warning when an old one disappears.

### Why the verification rules use targeted checks

The Release suite took about 10 s. Debug took 92 s, and the sanitizer configurations also exercise assertions. Most of the sanitizer runtime came from `filelist_tests`. For that reason, the verification rules select `filelist_tests` cases based on the changed code.

For clang-tidy, the path-sensitive analyzer dominated the slowest translation unit. Checking a header through an including translation unit exercises its compile flags. The parallel scan covers widely included headers and changes to the tidy configuration.

## 2. Benchmarks

For routine changes, use [AGENTS.md](../AGENTS.md#benchmarks) and the [quick checks and saved baselines](../bench/baselines/README.md). The measurements and commands below cover full comparisons for optimization work, suspected regressions, and explicit requests.

### Every benchmark mode as it was before this change

Each row shows a single unpinned run wrapped in `timeout`. "Default size" means 10 M files and 1 M dirs for `filelistbench`, and 4 Mi entries for `graphbench`.

| Benchmark | Command | Wall time |
|---|---|---|
| filelistbench | `--files 1000000 --dirs 100000 --reps 1 --only index` / `filter` / `sort` / `latency` | 0.2 / 0.4 / 1.2 / 2.4 s |
| | same with `--rank` | 0.2 / 0.5 / 1.2 / 2.5 s |
| | default size, `--reps 1 --only index` / `filter` / `sort` / `latency` | 1.9 / 4.5 / 14.6 / 13.0 s |
| | default size, `--reps 1 --rank --only filter --query Q`, each of the 7 default queries | 1.7-2.4 s each |
| | default size, `--reps 1 --rank --only index` / `sort` / `latency` | 1.9 / 14.6 / 13.0 s |
| | `--only filter` (default reps 5) / with `--rank` | 15.5 / 20.4 s |
| | everything, defaults / with `--rank` | **78.3 / 83.7 s** |
| graphbench | `--entries 1000000 --reps 1` | 0.6 s |
| | `--reps 1` / `--reps 3` / defaults (reps 7) | 2.3 / 5.3 / 11.2 s |
| | `--entries 8388608` | 25.3 s |
| bench/graphbench.sh | `bench/graphbench.sh 3` / `bench/graphbench.sh 5` | ~34 / ~56 s (3 or 5 × 11.2 s) |
| scandirs | `scandirs /usr 8`, warm cache (231 k files, 33 k dirs) | 0.1 s (scan 76-123 ms) |
| scanmounts | `scanmounts` | 0.02 s |
| gentree | `gentree 10000` (writes `gentree_10000/`, 59 MB, into the current directory, on tmpfs here) | 0.09 s |

At default size, `filelistbench` setup takes ~1.5 s for the synthetic tree and ~0.3 s for the untimed index build. Each `graphbench` launch takes ~0.6 s for tree setup and propagation.

### The 30-minute run

In the recorded run, a full `filelistbench --rank` took 84 s. Every `--rank` section stayed within 1.4× of its unranked twin.

The high total cost comes from multiplying launches and repetitions. Comparing the full default run with 3 launches per side takes `6 × ~80 s` (about 8 min) before any rebuild. Increasing `--reps` scales the filter and sort sections linearly, but not the cancel-latency section.

The earlier estimate used a single 17 s section instead of the full run. Before you run a comparison, time one launch of the exact command first. Then multiply that time by `2 × launches` to estimate the total cost.

### Method

- **Comparison harness**: `bench/abcompare.sh` runs the baseline and changed binaries in alternating fresh processes (`B N B N …`), pinned with `taskset`. For each metric, it prints the median per-launch value, delta, spread per side, Mann-Whitney rank statistic `z`, and verdict. A `SLOWER` or `FASTER` verdict requires `|z| ≥ 1.96` **and** `|delta| ≥ 3 %`. With 3 launches per side, `|z| = 1.96` means the launches of the two sides did not overlap.
- **Noise (A/A)**: the A/A test copied the same build to two files and compared them twice per command. Each comparison runs `2 × n` launches of identical code.
- **Layout control**: the layout control rebuilt the code with a behavior-neutral change (the 5 % injection patch compiled at 0 %). Different binaries change code alignment and physical page placement. That alone can shift a timing by up to ~3 % with no behavior change (`flame largest` +2.7 %, `z = 5.2`). The 3 % threshold sits above that noise floor.
- **Detection**: a test build spun for 5 % of its elapsed time when each measured core function returned. The harness compared it against the 0 % build. The measured functions were `FileIndex::build`, `runFileQuery`, `sortFileRows`, `selectStrip`, `PackedTreeMap::build`, `HeaderTreeMap::build`, `FlameGraph::build`, `Scanner::propagate`, and `Scanner::scan`. This patch lived in a scratch copy of the tree and is not in the repository. A timed region sometimes includes work outside the injected function, such as freeing a result vector. Because of that extra work, the measured delta can measure slightly below 5 %.

### Recommended commands per code area

Use these commands for **full comparisons**. The 120-second limit applies to the whole comparison. Wrap each `bench/abcompare.sh` call in `timeout 120` because its own timeout is per launch.

The standard packed run exceeded 120 seconds on December 17. If needed, run `--only packed --reps 3` with five launches per side. Report the reduced repetitions when you use it.

See the [2026-12-17 benchmark timings](benchmark-timings.md) for updated comparison costs, including metadata filters, extra sort keys, and the packed treemap timeout. The table below keeps the original timings alongside the noise and slowdown detection measurements.

From the repository root, run the setup below and your table command **in the same Bash invocation**. The table command needs `$base` from the setup. The baseline defaults to `HEAD`. Pass a revision to `bench/buildbase.sh` when you compare against another commit.

```bash
set -eo pipefail
cmake --build build
base=$(bench/buildbase.sh | tail -n 1)
# Append the command for the changed code from the table below.
```

Keep other heavy work idle during the comparison. For a command not in the table, time one launch with `timeout` first. Multiply that time by twice the launch count before you run the comparison.

Column definitions:

- **Wall**: measured time of the whole comparison, both sides.
- **A/A**: largest absolute median delta across the two A/A comparisons. This counts only metrics of ≥ 5 ms (`filelistbench`) or ≥ 1 µs (`graphbench`).
- **5 % injected**: median delta from the injected build, and how many metrics the verdict flagged.

| Area (files) | Command | Wall | A/A | Layout | 5 % injected |
|---|---|---|---|---|---|
| Scanner: scan workers, `DirWorkQueue`, `filesystem` (`scanner.cpp`, `dirworkqueue.h`) | `bench/abcompare.sh -n 40 -c 0-7 -m '^scan$' "$base/scandirs" build/scandirs /usr 8` | 7 s | 0.5 % | 0.8 % | +4.1 %, flagged (z = 5.0) |
| Scanner: `propagate()` | `bench/abcompare.sh -n 20 "$base/graphbench" build/graphbench --only propagate` | 27 s | 0.7 % | 0.9 % | +6.3 %, flagged |
| `DirEntry` / `DirEntryStore` / `NameStore` layout | `bench/abcompare.sh -n 10 "$base/graphbench" build/graphbench --only cold,walk`. Also run the file index row if it reads the changed fields. | 48 s | 0.7 % | 0.2 % | cold +5.2 %, flagged (`walk` is benchmark code and had no injection) |
| `PackedTreeMap` (`packedtreemap.*`) | `bench/abcompare.sh -n 5 "$base/graphbench" build/graphbench --only packed` | 83 s | 3.6 % (`packed deep`, z = 1.2), others 1.1 % | 1.2 % | +4.7 … +6.3 %, 3/3 flagged |
| `HeaderTreeMap` (`headertreemap.*`) | `bench/abcompare.sh -n 10 "$base/graphbench" build/graphbench --only header` | 33 s | 0.5 % | 0.3 % | +4.3 … +4.7 %, 3/3 flagged |
| `FlameGraph` (`flamegraph.*`) | `bench/abcompare.sh -n 20 "$base/graphbench" build/graphbench --only flame` | 28 s | 1.4 % | 2.7 % | +4.7 … +7.4 %, 3/3 flagged |
| `treemapcommon.h` (both treemaps) | Both the packed and header commands | 116 s | as above | | |
| File index (`fileindex.*`) | `bench/abcompare.sh -n 10 -c 0-7 "$base/filelistbench" build/filelistbench --only index` | 44 s | 0.2 % | 0.1 % | +5.6 %, flagged |
| Filter and match (`filequery.*`, `filematch.*`, `filefilter.cpp`) | `bench/abcompare.sh -n 5 -c 0-7 "$base/filelistbench" build/filelistbench --only filter --reps 3` | 59 s | 1.2 % | 0.9 % | +4.4 … +6.2 %, 10/10 flagged |
| Sort (`filesort.cpp`, `sortFileRows`, `filesortkeys.h`) | `bench/abcompare.sh -n 3 -c 0-7 "$base/filelistbench" build/filelistbench --only sort --no-std-sort --reps 3` | ~85 s | 0.7 % | 1.3 % | +4.0 … +6.4 %, 18/18 flagged |
| Ranking and strip (`filestrip.*`, ranking in `filematch.*` / `filefilter.cpp`) | `bench/abcompare.sh -n 10 -c 0-7 "$base/filelistbench" build/filelistbench --rank --only filter --reps 3 --query a --query .iso --query qx` | 94 s | threads=1: 0.5 %. threads=8 and strip: 2.8 %. | 2.8 % | +3.3 … +5.6 %, 7/8 flagged (`selectStrip 'a' size` +5.4 % with z = 1.8 missed) |
| Saved scans (`src/core/savedscan/`) | `bench/abcompare.sh -n 3 -c 0-7 "$base/savedscanbench" build/savedscanbench --reps 3`. Build the baseline with `bench/buildbase.sh HEAD savedscanbench`. The revision must contain this benchmark. | 25 s | 0.7 % (one comparison, times only) | not measured | not measured |
| Cancel checks (`cancelticket.h`, check sites) | The command for the changed code. Also run `timeout 60 build/filelistbench --only latency` once (13 s). | | | | Reports latency in ms for visual comparison, not as a 5 % metric |
| UI (`src/ui/`) | none | | | | No UI benchmark exists. If a UI change affects graph construction, run that graph's command. |

The sort measurement used 4 launches per side (113 s). Analyzing only the first 3 launches gave the same result. Those 3 launches produced 0 false verdicts in 54 A/A and layout rows, and flagged 18/18 injected rows. Therefore, the table recommends 3 launches.

### What does not reach ~5 % within 2 minutes

- **Full-suite runs**: full `graphbench` with 3 launches per side took 66 s. In an A/A run, it produced one false `SLOWER` verdict (`flame deep` +3.0 %). It also missed the injected `packed deep` slowdown because of one outlier launch. The full `filelistbench` run takes ≥ 8 min for 3 launches per side and does not fit in the budget. Use the narrow per-area commands above.
- **`filelistbench` values below ~5 ms**: `filelistbench` prints times at 0.1 ms resolution. In A/A runs, `selectStrip 'qx'` (1.1 ms) and unranked `filter 'a'` and `filter ''` (≈ 2 ms) moved by up to 25 %. Ignore their verdicts.
- **Multithreaded filters with `--rank`** (`filter … threads=8` with `--rank`): launch spread reached 26 %. The layout control flagged `filter 'zzzq' threads=8` at +6.1 % with no behavior change. Use the `threads=1` rows from the same run as the reliable signal. The narrowed ranking command in the table uses 3 queries and 10 launches. In A/A and layout runs, its `threads=8` and `strip` rows stayed within 2.8 %. A 5 % slowdown is detectable there, but marginal: `selectStrip 'a' size` (+5.4 % injected) missed the verdict. Do not use a strip-only variant (`--rank --only strip --query a --query .iso`, 15 launches, 60 s). That variant gave a false `FASTER` verdict at −3.1 % on the same row.
- **Small `scandirs` phases** (`propagate`, `categorize`, `sort`, all < 3 ms): two byte-identical copies differed by 4 % (`z = −5`) on `propagate`. Use the `graphbench --only propagate` row instead. The `scan` phase is reliable.
- **`walk`** (`--only cold,walk`): `walk` is benchmark code, not a core function. It reflects layout changes to `DirEntry` and the store, but the injection test could not cover it. Its A/A noise is 0.1 %.
- **Cold-cache scans**: measuring cold-cache scans requires root privileges to drop the page cache. `scandirs` measures warm-cache scans only.

When a human asks for more confidence beyond the 2-minute budget, use these longer commands:

- **All graph layout metrics**: run `bench/abcompare.sh -n 8 "$base/graphbench" build/graphbench` (~3 min). To match the format in `bench/bench.result.txt`, run `bench/graphbench.sh 5` on each binary instead.
- **Tighter multithreaded ranking and strip**: run the ranking command from the table with `-n 20` (~3 min).
- **Full file-list suite**: run `bench/abcompare.sh -n 3 -c 0-7 -t 200 "$base/filelistbench" build/filelistbench` (~8 min, or ~8.5 min with `--rank`).

### Rules for full comparisons

1. Measure the narrowest section that runs the changed code, using the launch count from the table. Launch count matters more than `--reps`. Variation across launches (memory placement, ASLR, and frequency) is larger than variation across repetitions inside one process.
2. Alternate the baseline and changed binaries. `bench/abcompare.sh` does this automatically, so slow drift in temperature or background load affects both sides equally.
3. Treat `|delta| < 3 %` as noise. Code layout alone moved results that far in the recorded runs.
4. Read the correctness warnings. The script compares `graphbench` checksums and `filelistbench` row and hit counts across all launches. If a code change affects those outputs, it is not a pure performance change.
5. Build the baseline with `bench/buildbase.sh`. It extracts the revision with `git archive` into a directory outside the working tree. It does not touch your branch, stash, or index. It compiles the baseline with the working tree's `bench/*.cpp` so both sides run the same harness. Never edit a script while a comparison runs it, because Bash reads scripts while executing them.

## 3. Changes made to the benchmark tools

All defaults stay the same, so `bench/bench.result.txt` stays comparable. The default output format matches the previous binaries.

- `filelistbench`:
  - `--only` accepts a comma-separated list and checks each section name. The new `strip` section times only `selectStrip`. It requires `--rank` and computes the ranking in one untimed filter. `--only filter --rank` still includes the strip timings, as before.
  - `--sort-keys size,mtime,links,name` limits the sort section to the listed keys.
  - `--no-std-sort` skips the serial `std::sort` reference. That reference measures no project code and takes about 9 s of the ~50 s default sort section.
- `graphbench`:
  - `--only propagate,cold,walk,packed,header,flame` selects specific measurement groups. Warm `packed` takes 8.4 s of an 11.2 s default launch, so header or flame changes can now skip it.
- `bench/abcompare.sh` (new): runs the alternating, pinned before/after comparison described above. It parses the output of `graphbench`, `filelistbench`, and `scandirs`.
- `bench/buildbase.sh` (new): builds the baseline binaries for a revision (default `HEAD`).

## 4. Not done here, worth considering

- **CI (out of scope for this change)**:
  - On every push: format check, Release build, and `ctest` (≈ 40 s).
  - Next stage: cppcheck and parallel clang-tidy on `src/` (≈ 80 s with 16 jobs).
  - Nightly: ASan + UBSan and TSan `ctest`, because `filelist_tests` takes minutes under a sanitizer.
- Print `filelistbench` times with more decimal places so sub-5 ms metrics become usable. We skipped this because it changes the default output.
- Add a size knob to `filelist_tests` so sanitizer runs of the slow cases take seconds instead of minutes.
- Review the cppcheck findings recorded above when you edit the affected code.
