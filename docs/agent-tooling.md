# Verification tooling for agents: measurements and reasoning

This is the evidence behind the **Verification** rules in [`AGENTS.md`](../AGENTS.md). It records how long
each check takes, how noisy each benchmark is, and which benchmark command can detect a ~5 % slowdown
within the 2-minute comparison budget. The timings come from the machine below on 2026-12-03.
Commit `9be0409` records the measurements and benchmark harness. Its parent `822e825` has the
same application and test sources. The original measurements do not identify a checkout for each run.

## Machine

| | |
|---|---|
| CPU | AMD Ryzen 7 7800X3D, 8 cores / 16 threads, 96 MiB L3 (V-Cache), boost on |
| Frequency control | `amd-pstate-epp` active, governor `powersave`, EPP `balance_performance` |
| SMT layout | CPUs 0-7 are one thread per core; 8-15 are their SMT siblings |
| Pinning used | single-threaded benchmarks (`graphbench`): CPU 6 (the `graphbench.sh` default); multithreaded (`filelistbench`, `scandirs`): CPUs 0-7 |
| Memory | 30 GiB, THP `enabled=always`, `defrag=madvise` |
| OS / toolchain | openSUSE Tumbleweed, kernel 7.2.9; GCC 16.2.1; clang-format / clang-tidy 23.1.2; cppcheck 2.22.0; CMake 4.4.4; Ninja 1.13.2 |
| Filesystems | `/usr` ext4, `/home` xfs, `/tmp` tmpfs |

The desktop session stayed open during the measurements (no isolated cores, no fixed clocks). That is
what an agent works with day to day, so the noise numbers include it.

## 1. Checks other than benchmarks

### Timings

These entries describe the timed operations. CTest invocations shown without a directory were timed
in the corresponding build directory. Use the root-relative commands in [AGENTS.md](../AGENTS.md#verification)
when verifying a change.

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
| | `src/core/filelist/filequeryrunner.cpp` | 10.6 s | also relinks every bench and test |
| | `src/core/direntrystore.h` | 24.8 s | header included everywhere = full rebuild |
| Tests, Release | `ctest --test-dir build` | 9.9 s | `filelist_tests` is 9.2 s of it; `-j16` does not help (9.4 s) |
| Tests, Debug | `ctest --test-dir buildd` | 91.6 s | `filelist_tests` 90.9 s; `-j16` 89.3 s |
| clang-tidy, all of `src/` | `scripts/tidy.sh` | 156 s | serial |
| clang-tidy, all, parallel | `run-clang-tidy -p build -quiet -j 16 -config-file=.clang-tidy 'src/.*\.cpp$'` | 76 s | bounded by the slowest file |
| clang-tidy, one file | `clang-tidy -p build --config-file=.clang-tidy --quiet src/core/filelist/filequeryrunner.cpp` | 67.6 s | 65 s of it is `clang-analyzer-*`; without the analyzer: 2.0 s |
| | `… src/ui/mainwindow.cpp` | 8.8 s | |
| | `… src/core/scanner.cpp` | 3.4 s | |
| | `… src/core/packedtreemap.cpp` | 0.7 s | |
| cppcheck, `src/` | `scripts/cppcheck.sh` | 0.1-1.1 s warm, 2.9 s cold | cache in `build/cppcheck-src`; cold with `-j16`: 0.6 s |
| cppcheck, everything | `scripts/cppcheck.sh --all` | 11.7 s | includes `tests/` (doctest) and `bench/` |
| cppcheck during build | `-DENABLE_CPPCHECK=ON`, clean build | 28.0 s | +2.7 s over a plain clean build; one-file rebuild unchanged (10.5 s) |
| ASan | `-DLDIRSTAT_SANITIZE=address`: clean build / `ctest -j16` | 14.6 s / 261 s | `filelist_tests` 260.6 s, every other test < 1 s |
| UBSan | `-DLDIRSTAT_SANITIZE=undefined`: clean build / `ctest -j16` | 17.4 s / 132 s | `filelist_tests` 132.0 s |
| ASan + UBSan | `-DLDIRSTAT_SANITIZE=address,undefined`: clean build / `ctest -j16` | 22.1 s / 321 s | `filelist_tests` 320.7 s; `ctest -j16 -E filelist_tests` 0.7 s |
| TSan | `-DLDIRSTAT_SANITIZE=thread`: clean build / `ctest -j16` | 13.1 s / 629 s | `filelist_tests` 629.1 s |
| TSan, targeted | `scanner_tests` + `dirworkqueue_tests` | 1.3 s | |
| | `filelist_tests -tc='cancellation*'` | 42 s | cancellation cases selected by the wildcard |

The sanitizer builds follow the comment in `CMakeLists.txt` (no `CMAKE_BUILD_TYPE`, so `-O0` and asserts on)
and must live in their own build directory (for example `build-asan/`), never in `build/`.
`direntrystore_tests_allocation_failure` is not registered in sanitizer builds, so those runs have 9 tests.

`filelist_tests` per test case (select cases with `-tc='<prefix>*'`, e.g. `-tc='sort*'`):

| Test case | Release | ASan + UBSan | TSan |
|---|---|---|---|
| ranking: off returns today's rows … on matches the same rows in every order | 2.9 s | 102 s | 194 s |
| filter: matches brute force and is identical with 1 and N threads | 1.3 s | 79 s | 150 s |
| sort: multi-block merge sort matches a reference … | 1.5 s | 46 s | 98 s |
| strip: selectStrip orders by (tier, sort column, row) … | 1.5 s | 42 s | 80 s |
| ranking: classifyFileRow and the runner's tiers match a brute-force classification … | 0.6 s | 34 s | 64 s |
| cancellation: a ticket bumped partway stops a large filter and a large sort | 1.4 s | 17 s | 37 s |
| cancellation: a ticket bumped before the start stops every phase at once | 0.07 s | 3.0 s | 5.5 s |
| index: ranges on a random deep tree, including a nested root | 0.03 s | 0.5 s | 0.9 s |
| everything else | < 0.01 s | < 0.1 s | < 0.1 s |

### Static analysis observations on 2026-12-03

- The clang-tidy 23 cleanup recorded in `5cfe70c` produced a clean run of
  `scripts/tidy.sh`. It disabled `bugprone-signed-bitwise`, fixed other findings, and documented
  the remaining exceptions with `NOLINT`.
- The measurement report in `9be0409` recorded six cppcheck findings in `src/`: four
  `uninitMemberVarNoCtor` diagnostics for `EntryStat` in `scanner.cpp` and two const suggestions.
  The `--all` run also covered findings in `tests/` and `bench/`. Compare diagnostics by check,
  location, and cause. Totals alone can hide a new warning when an old one disappears.

### Why the verification rules use targeted checks

The Release suite took about 10 s. Debug took 92 s, and the sanitizer configurations also exercise
assertions. Most of the sanitizer runtime came from `filelist_tests`, which is why the verification
rules select its cases by the changed code. For clang-tidy, the path-sensitive analyzer dominated
the slowest translation unit. Checking a header through an including translation unit exercises its
compile flags. The parallel scan covers widely included headers and changes to the tidy configuration.

## 2. Benchmarks

For routine changes, follow [AGENTS.md](../AGENTS.md#benchmarks) and the
[quick checks and saved baselines](../bench/baselines/README.md). The measurements and commands
below cover full comparisons for optimization work, suspected regressions and explicit requests.

### Every benchmark mode as it was before this change

Single runs, no pinning, wrapped in `timeout`. "Default size" is 10 M files / 1 M dirs for `filelistbench`
and 4 Mi entries for `graphbench`.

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
| gentree | `gentree 10000` (writes `gentree_10000/`, 59 MB, into the current directory; here on tmpfs) | 0.09 s |

Fixed setup per `filelistbench` launch at default size: ~1.5 s for the synthetic tree plus ~0.3 s for
the untimed index build. Per `graphbench` launch: ~0.6 s for the tree and propagate.

### The 30-minute run

In the recorded run, a full `filelistbench --rank` took 84 s, and every `--rank`
section was within 1.4× of its unranked twin. The cost comes from multiplying: a before/after
comparison of the full default run with 3 launches per side is 6 × ~80 s ≈ 8 min before any rebuild,
and `--reps` scales the filter and sort sections linearly (the cancel-latency section does not). The
earlier estimate was based on a single 17 s section, not the full run. The rule this leads to: time one
launch of the exact command first, then multiply by 2 × launches before starting a comparison.

### Method

- `bench/abcompare.sh` runs the baseline and the changed binary in alternating fresh processes
  (B N B N …), pinned with `taskset`. For each metric it prints the median of the per-launch values,
  delta, the launch-to-launch spread per side, a Mann-Whitney rank statistic `z` and a verdict.
  SLOWER/FASTER needs |z| ≥ 1.96 **and** |delta| ≥ 3 %. With 3 launches per side, |z| = 1.96 means every
  launch of one side was beyond every launch of the other side.
- Noise (A/A): the same build copied to two files and compared, twice per command (each comparison
  holds 2 × n launches of the same code).
- Layout control: a rebuild with a different but behaviour-neutral change (the injection below
  compiled with 0 %). Different binaries move code alignment and physical page placement, and this
  can shift a timing by up to ~3 % with no change in behaviour (`flame largest` +2.7 %, z = 5.2). The 3 %
  threshold sits above that.
- Detection: a build that spins for 5 % of its own elapsed time on return from each measured core
  function (`FileIndex::build`, `runFileQuery`, `sortFileRows`, `selectStrip`, `PackedTreeMap::build`,
  `HeaderTreeMap::build`, `FlameGraph::build`, `Scanner::propagate`, `Scanner::scan`), compared with the
  0 % build. The patch lived in a scratch copy of the tree and is not part of the repository. The timed
  region sometimes holds work outside the injected function, such as freeing a result vector, so the
  measured delta can come out a little below 5 %.

### Recommended commands per code area

Use these for **full comparisons**. The 120-second limit applies to the whole comparison.
Wrap each `bench/abcompare.sh` invocation in `timeout 120` because its own timeout is per launch.
The standard packed run exceeded the limit on December 17. Use `--only packed --reps 3` with
five launches per side if necessary and disclose the reduced repetitions.

See the [2026-12-17 benchmark timings](benchmark-timings.md) for updated comparison costs, including
metadata filters, additional sort keys and the packed treemap timeout. The table below retains the
original timings alongside the noise and slowdown detection measurements.

From the repository root, run this setup and the selected table command **in the same Bash invocation**
so the command can use `$base`. The baseline defaults to `HEAD`. Pass a revision to `bench/buildbase.sh`
when comparing against another commit.

```bash
set -eo pipefail
cmake --build build
base=$(bench/buildbase.sh | tail -n 1)
# Append the command for the changed code from the table below.
```

Keep other heavy work idle during the comparison. For a command outside the table, time one launch
with `timeout` and multiply by twice the launch count before starting the comparison.

"Wall" is the measured time of the whole comparison, both sides. "A/A" is the largest absolute median
delta over the two A/A comparisons, counting only metrics of ≥ 5 ms (`filelistbench`) or ≥ 1 µs
(`graphbench`). "5 % injected" is the median delta the injected build produced and how many of the
metrics the verdict flagged.

| Area (files) | Command | Wall | A/A | Layout | 5 % injected |
|---|---|---|---|---|---|
| Scanner: scan workers, `DirWorkQueue`, `filesystem` (`scanner.cpp`, `dirworkqueue.h`) | `bench/abcompare.sh -n 40 -c 0-7 -m '^scan$' "$base/scandirs" build/scandirs /usr 8` | 7 s | 0.5 % | 0.8 % | +4.1 %, flagged (z = 5.0) |
| Scanner: `propagate()` | `bench/abcompare.sh -n 20 "$base/graphbench" build/graphbench --only propagate` | 27 s | 0.7 % | 0.9 % | +6.3 %, flagged |
| `DirEntry` / `DirEntryStore` / `NameStore` layout | `bench/abcompare.sh -n 10 "$base/graphbench" build/graphbench --only cold,walk`. Also run the file index row if it reads the changed fields. | 48 s | 0.7 % | 0.2 % | cold +5.2 %, flagged (`walk` is benchmark code, so nothing was injected there) |
| `PackedTreeMap` (`packedtreemap.*`) | `bench/abcompare.sh -n 5 "$base/graphbench" build/graphbench --only packed` | 83 s | 3.6 % (`packed deep`, z = 1.2); others 1.1 % | 1.2 % | +4.7 … +6.3 %, 3/3 flagged |
| `HeaderTreeMap` (`headertreemap.*`) | `bench/abcompare.sh -n 10 "$base/graphbench" build/graphbench --only header` | 33 s | 0.5 % | 0.3 % | +4.3 … +4.7 %, 3/3 flagged |
| `FlameGraph` (`flamegraph.*`) | `bench/abcompare.sh -n 20 "$base/graphbench" build/graphbench --only flame` | 28 s | 1.4 % | 2.7 % | +4.7 … +7.4 %, 3/3 flagged |
| `treemapcommon.h` (both treemaps) | the packed and the header command | 116 s | as above | | |
| File index (`fileindex.*`) | `bench/abcompare.sh -n 10 -c 0-7 "$base/filelistbench" build/filelistbench --only index --checks on` | 44 s | 0.2 % | 0.1 % | +5.6 %, flagged |
| Filter and match (`filequery.*`, `filematch.*`, `filefilter.cpp`) | `bench/abcompare.sh -n 5 -c 0-7 "$base/filelistbench" build/filelistbench --only filter --checks on --reps 3` | 59 s | 1.2 % | 0.9 % | +4.4 … +6.2 %, 10/10 flagged |
| Sort (`filesort.cpp`, `sortFileRows`, `filesortkeys.h`) | `bench/abcompare.sh -n 3 -c 0-7 "$base/filelistbench" build/filelistbench --only sort --checks on --no-std-sort --reps 3` | ~85 s | 0.7 % | 1.3 % | +4.0 … +6.4 %, 18/18 flagged |
| Ranking and strip (`filestrip.*`, ranking in `filematch.*` / `filefilter.cpp`) | `bench/abcompare.sh -n 10 -c 0-7 "$base/filelistbench" build/filelistbench --rank --only filter --checks on --reps 3 --query a --query .iso --query qx` | 94 s | threads=1: 0.5 %; threads=8 and strip: 2.8 % | 2.8 % | +3.3 … +5.6 %, 7/8 flagged (`selectStrip 'a' size` +5.4 % with z = 1.8 was not) |
| Cancel checks (`cancelticket.h`, check sites) | the command for the changed code, using `--checks both` for `filelistbench`. Also run `timeout 60 build/filelistbench --only latency` once (13 s) | | | | latency is reported in ms and compared by eye, not as a 5 % metric |
| UI (`src/ui/`) | none | | | | No UI benchmark exists. A UI change that alters how a graph is built uses that graph's command. |

The sort row was measured with 4 launches per side (113 s). Re-analysing the first 3 launches of the
same runs gives the same result (0 false verdicts in 54 A/A and layout rows, 18/18 injected rows
flagged), so the recommendation is 3 launches.

### What does not reach ~5 % within 2 minutes

- **Full-suite runs.** The full `graphbench` with 3 launches per side (66 s) produced one false SLOWER
  in an A/A run (`flame deep` +3.0 %) and missed the injected `packed deep` (one outlier launch). The
  full `filelistbench` does not fit at all (≥ 8 min for 3 launches per side). Use the narrow per-area
  commands above.
- **filelistbench values below ~5 ms.** They are printed with 0.1 ms resolution: `selectStrip 'qx'`
  (1.1 ms), `filter 'a'` and `filter ''` without `--rank` (≈ 2 ms) moved by up to 25 % in A/A runs.
  Ignore their verdicts.
- **Multithreaded filters with `--rank`** (`filter … threads=8` with `--rank`): launch spread up to 26 %;
  the layout control flagged `filter 'zzzq' threads=8` at +6.1 % with no change in behaviour. The
  threads=1 rows of the same run are the reliable ones. With the narrowed ranking command in the table
  (3 queries, 10 launches) the threads=8 and strip rows stayed within 2.8 % in A/A and layout runs, and a
  5 % slowdown is detectable but marginal there: `selectStrip 'a' size` (+5.4 % injected) missed the
  verdict. A strip-only variant (`--rank --only strip --query a --query .iso`, 15 launches, 60 s) gave a
  false FASTER at −3.1 % on the same row, so it is not recommended.
- **Small `scandirs` phases** (`propagate`, `categorize`, `sort`, all < 3 ms): two byte-identical copies
  differed by 4 % with z = −5 on `propagate`. Use the `graphbench --only propagate` row instead. The
  `scan` phase is fine.
- **`walk`** (`--only cold,walk`) is benchmark code. It shows layout changes to `DirEntry` and the store,
  but no core function sits in it, so the injection test could not cover it. A/A noise for it is
  0.1 %.
- **Cold-cache scans** cannot be measured without root (dropping the page cache). `scandirs` measures
  warm-cache scans only.

Longer commands for when a human asks for more confidence (beyond the 2-minute budget):

- Graph layouts with every metric: `bench/abcompare.sh -n 8 "$base/graphbench" build/graphbench`
  (~3 min), or `bench/graphbench.sh 5` on each binary for the format in `bench/bench.result.txt`.
- Ranking and strip with the multithreaded rows tighter: the ranking command with `-n 20` (~3 min).
- The full file-list suite: `bench/abcompare.sh -n 3 -c 0-7 -t 200 "$base/filelistbench" build/filelistbench`
  (~8 min; add `--rank` for ~8.5 min).

### Rules for full comparisons

1. Measure the narrowest section that runs the changed code, with the launch count from the table. The
   launch count matters more than `--reps`: launch-to-launch variation (memory placement, ASLR,
   frequency) is larger than the variation between reps inside one process.
2. Alternate the baseline and the changed binary (the script does), so a slow drift in temperature or
   background load hits both sides equally.
3. Treat |delta| < 3 % as noise. Code layout alone moved results that far in the recorded runs.
4. Look at the correctness warnings: the script compares `graphbench` checksums and `filelistbench`
   row and hit counts across all launches. A change that alters them is not a pure performance change.
5. Build the baseline with `bench/buildbase.sh`. It extracts the revision with `git archive` into a
   directory outside the working tree, without touching the branch, the stash or the index, and builds it
   with the working tree's `bench/*.cpp`, so both sides run the same harness. Never edit a script while a
   comparison that uses it is running: bash reads scripts while it runs them.

## 3. Changes made to the benchmark tools

All defaults are unchanged, so `bench/bench.result.txt` stays comparable. The default output format is
identical (checked against the previous binaries).

- `filelistbench`
  - `--only` takes a comma-separated list and checks the names. The new section `strip` times only
    `selectStrip` (needs `--rank`; the ranking comes from one untimed filter). `--only filter --rank`
    still includes the strip timings, as before.
  - `--checks on|off|both` times only the run with the cancel checks on, or off. This halves the time
    when the comparison is not about the cancel checks themselves.
  - `--sort-keys size,mtime,links,name` limits the sort section to those keys.
  - `--no-std-sort` skips the serial `std::sort` reference. It measures no project code and costs about
    9 s of the ~50 s sort section at the default reps.
- `graphbench`: `--only propagate,cold,walk,packed,header,flame` selects measurement groups. Warm
  `packed` dominates a default launch (8.4 of 11.2 s), so a header or flame change no longer waits for
  it.
- `bench/abcompare.sh` (new): the interleaved, pinned before/after comparison described above. It reads
  the output of `graphbench`, `filelistbench` and `scandirs`.
- `bench/buildbase.sh` (new): builds the baseline binaries for a revision (default `HEAD`).

## 4. Not done here, worth considering

- CI (out of scope for this change): format check, Release build and `ctest` (≈ 40 s) on every push;
  cppcheck and the clang-tidy run on `src/` (≈ 80 s with 16 jobs) next; ASan + UBSan and TSan `ctest`
  nightly, since `filelist_tests` takes minutes under a sanitizer.
- Print `filelistbench` times with more decimals, so sub-5 ms metrics become usable. Not done because it
  changes the default output.
- Add a size knob to `filelist_tests`, so the sanitizer runs of the slow cases take seconds instead of
  minutes.
- Review the cppcheck findings recorded above when working on the affected code.
