# Verification commands for the attached stage

Both roles request these commands from the isolated build operator at the repository root. The numbered brief selects the sanitizer cases, analysis scope and benchmark rows. Run on the actual mixed build. Keep each candidate's evidence separate. A failed, skipped or zero-case check is unresolved.

## Release and analysis for every stage

Use fresh Ninja directories with `ENABLE_CPPCHECK=OFF` (the default). In Bash, set `edited` to an array of all edited C++ source and header paths and `units` to the changed implementation files and including translation units named in the brief. The implementer formats after each logical batch. Reviewers verify the exact submitted files without reformatting them.

```bash
set -eo pipefail
clang-format -i "${edited[@]}"       # implementer only
scripts/build.sh
cmake --build build
scripts/format.sh --check
ctest --test-dir build --output-on-failure --no-tests=error
```

`scripts/build.sh` sets Release and enables tests. Run each check independently if an earlier failure prevents collection. No Debug CTest.

```bash
scripts/cppcheck.sh                  # src only
scripts/cppcheck.sh --all            # instead, once if tests/ or bench/ C++ changed
clang-tidy -p build --config-file=.clang-tidy --quiet "${units[@]}"
run-clang-tidy -p build -quiet -j 16 -config-file=.clang-tidy 'src/.*\.cpp$'
```

Use the last command for widely included headers, the preceding one for narrow changes. Include a consumer even for header-only edits. Check individual diagnostics introduced anywhere, including unchanged consumers. Compare the same check, location and cause on the previous approved build if uncertain. Record existing findings separately. Always run both `filelist_tests` and `filelistfilters_tests` via full CTest. The latter covers minute conversion, local fixed presets, adjacent older ranges, whole days and open ends. It does not exercise worker jobs.

## Memory and threading

**Memory** covers buffers, arena access and index arithmetic. Set `cases` to the comma-separated doctest patterns in the brief. Confirm each prefix actually matches cases. Run additional cases for any expanded scope.

```bash
set -e
cmake -B build-asan -G Ninja -DBUILD_TESTING=ON -DLDIRSTAT_SANITIZE=address,undefined && cmake --build build-asan
ctest --test-dir build-asan --output-on-failure --no-tests=error -j16 -E '^filelist_tests$'
./build-asan/filelist_tests -tc="$cases"
```

**Threads** covers workers, work queues and cancel tickets, including a single-threaded algorithm that checks a ticket. Add the stage-specific TSan cases when indicated. No full TSan suite.

```bash
set -e
cmake -B build-tsan -G Ninja -DBUILD_TESTING=ON -DLDIRSTAT_SANITIZE=thread && cmake --build build-tsan
ctest --test-dir build-tsan --output-on-failure --no-tests=error -R '^(scanner_tests|dirworkqueue_tests)$'
./build-tsan/filelist_tests -tc='cancellation*'
```

## Freeze once before any replacement

Only the operator has the original checkout. Record `orig`, source and harness hashes, compiler, flags, CPU affinity, machine and benchmark defaults. Run the original Release suite and static checks. With a clean source revision matching the approved input, use the following private setup from `docs/agent-tooling.md`.

```bash
set -eo pipefail
orig=$(git rev-parse HEAD)
base=$(bench/buildbase.sh "$orig" filelistbench | tail -n 1)
sha256sum "$base/filelistbench" bench/filelistbench.cpp bench/abcompare.sh
timeout 60 "$base/filelistbench" --only latency
```

Keep a read-only copy of that executable and the output outside every agent export. The helper extracts source alongside its build and uses the working harness. If the intended original includes uncommitted source, build the exact frozen private copy in Release with the same harness instead. Record this choice. Never silently move the baseline to a later HEAD. Keep the toolchain and harness fixed or rebuild both sides from the pinned inputs.

## Timings and correctness

Use the original executable for each selected comparison. Also retain the last approved binary to isolate ambiguous changes. Run each command separately on an idle host, with the same Bash setup and `base` pointing to the private directory of the frozen executable. Set `out` to a new evidence directory per run. Use the same CPU set on both sides. Record any necessary affinity change. Defaults are 10 M files, 1 M directories, seed 42, requested threads 8.

```bash
set -eo pipefail
cmake --build build
checks=on
# Set checks=both instead for a stage tagged "polling".
# Index
timeout 120 bench/abcompare.sh -o "$out/index" -n 10 -c 0-7 "$base/filelistbench" build/filelistbench --only index --checks "$checks"
# Filter
timeout 120 bench/abcompare.sh -o "$out/filter" -n 5 -c 0-7 "$base/filelistbench" build/filelistbench --only filter --checks "$checks" --reps 3
# Sort
timeout 120 bench/abcompare.sh -o "$out/sort" -n 3 -c 0-7 "$base/filelistbench" build/filelistbench --only sort --checks "$checks" --no-std-sort --reps 3
# Rank (includes strip)
timeout 120 bench/abcompare.sh -o "$out/rank" -n 10 -c 0-7 "$base/filelistbench" build/filelistbench --rank --only filter --checks "$checks" --reps 3 --query a --query .iso --query qx
# Latency, once for a polling change
timeout 60 build/filelistbench --only latency
```

**Supplemental comparisons.** The current harness has a separate metadata section. The default Sort command times only size, mtime, links and name. For **Meta** repeat Filter with `--only meta` in place of `--only filter`. For **Extra keys** repeat Sort separately with `--sort-keys folder` and with `--sort-keys owner,group,perms`. Use distinct output directories. Folder includes Size-ordered input and sparse hits.

Allow two minutes per comparison excluding builds. Before non-table variants including `both`, time one exact launch with `time timeout 60 taskset -c 0-7 "$base/filelistbench" …` using the selected benchmark arguments. Multiply by twice the launch count. If too long, split on/off into separate comparisons at the listed launch count, then split by key or query as necessary. Record any split, reduced confidence or incomplete comparison. The script's own timeout is per launch. Do not run the full default benchmark as a substitute.

Submit the alternating raw launches and table of medians, percentage deltas, spread, z and verdict for each metric. Check for missing metrics, row and hit differences, warnings, index counts and memory bytes. Pair timings with exact row, tier and strip comparisons from tests. The harness does not certify order. Parsing is outside filter timing. Rank times strip selection for Size descending and Name ascending only. Compare latency medians, maxima and cancellation sample counts by eye, including stale, deep and wide jobs. It does not time every cancellation site.

Treat shifts under 3% as noise and disregard verdicts below 5 ms. The script flags at least 3% with |z| about 1.96 or greater. Inspect single-thread rank especially, as multithread results vary more. Investigate credible slowdowns, memory growth, worse cancellation or unexplained count changes. Report inconclusive results. Fix regressions or obtain explicit human approval for a quantified tradeoff before advancing.
