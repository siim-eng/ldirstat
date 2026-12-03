# AGENTS.md

Short repo notes for coding agents. Prefer code over prose when they disagree.

- Build: `scripts/build.sh` (or `cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build`)
- Stack: C++20, CMake, Ninja, Qt6 Widgets UI, stdlib-only core, pthread scanner threads
- Targets: `ldirstat_core`, `ldirstat_ui`, `LDirStat`, `scandirs`, `scanmounts`, `gentree`

## Git

- AI agents may create branches and commits only for temporary research work (prototypes, experiments).
- Permanent code changes are staged, committed and pushed only by a human. Agents edit the working tree
  and leave staging, committing and pushing to the human.

## Structure

- `scripts/`: repo helper scripts: `build.sh`, `format.sh`, `tidy.sh`, `cppcheck.sh`
- `src/core/`: no Qt; scanner, filesystem info, flamegraph/treemap layout, arena stores
- `src/core/filelist/`: File List search: file index, query parsing, filter/sort runner, match classes, best-match strip
- `src/ui/`: `MainWindow`, builder, dir column browser, graph widgets, scan progress, welcome screen
- `src/ui/filelist/`: File List window, hub, table model, row map, snapshot, highlight delegate
- `src/app/`: app entry point
- `bench/`: small benchmark tools

## Tooling

- Format `src/`, `tests/`, `bench/`: `scripts/format.sh` (`--check` to verify)
- clang-tidy `src/`: `scripts/tidy.sh`
- cppcheck `src/`: `scripts/cppcheck.sh`

## Verification

Times measured on a Ryzen 7 7800X3D. Measurements and reasoning: `docs/agent-tooling.md`.

- After every C++ edit: `scripts/format.sh` (0.3 s), then `cmake --build build` (1-25 s).
- Before handing back any C++ change: `ctest --test-dir build` (10 s). Skip Debug `ctest` (92 s) unless asked.
- Before handing back a `src/` change:
  - `scripts/cppcheck.sh` (≤ 3 s). Add `--all` (12 s) only if `tests/` or `bench/` changed.
  - `clang-tidy -p build --config-file=.clang-tidy --quiet <changed .cpp files>` (1-9 s per file, 68 s for
    `filequeryrunner.cpp`). Changed a widely included header or `.clang-tidy`: `run-clang-tidy -p build -quiet
    -j 16 -config-file=.clang-tidy 'src/.*\.cpp$'` (76 s) instead of the serial `scripts/tidy.sh` (156 s).
  - Both tools already report findings (57 tidy warning lines, 6 cppcheck findings). Report only new ones in
    code you changed.
- Sanitizers: use a separate build dir, e.g. `cmake -B build-tsan -G Ninja -DBUILD_TESTING=ON
  -DLDIRSTAT_SANITIZE=thread && cmake --build build-tsan` (~15 s).
  - Threads, work queues or cancel tickets changed: TSan, run `scanner_tests`, `dirworkqueue_tests` and
    `filelist_tests -tc='cancellation*'` (43 s). Full TSan `ctest` takes 10.5 min: only when a human asks.
  - Memory handling changed (arena stores, raw buffers, index math): `-DLDIRSTAT_SANITIZE=address,undefined`,
    run `ctest -j16 -E filelist_tests` (~1 s). If `src/core/filelist/` changed, also run the matching cases,
    e.g. `filelist_tests -tc='sort*'` (0.5-102 s per case; all of them take 5.3 min).
- Do not use `-DENABLE_CPPCHECK=ON`: it runs the same checks as `scripts/cppcheck.sh` and never fails.

### Benchmarks

Benchmark only changes that can affect speed in `src/core/`. One before/after comparison must take ≤ 2 min
(builds excluded).

1. Build the changed side with `cmake --build build`. Build the baseline with `base=$(bench/buildbase.sh | tail -1)`
   (`HEAD`; pass another revision as the first argument). It builds outside the working tree and does not touch
   git state.
2. Run the row for the code you changed, as `bench/abcompare.sh <args>`. It alternates the two binaries in fresh
   pinned processes. Do not run a full benchmark suite for a comparison.
3. For any other command, wrap it in `timeout`, time one launch first, and multiply by 2 × launches before
   starting. `--rank`, `--reps`, `--files` and `--entries` all scale the time.
4. Reading the result: SLOWER/FASTER needs |z| ≥ 1.96 and |delta| ≥ 3 %. Treat |delta| < 3 % as noise; a
   rebuild alone moves results that far. Ignore `filelistbench` rows under 5 ms (0.1 ms print resolution). A
   `WARNING: differs` line means checksums or row counts changed, so behaviour changed.
5. Do not run other heavy work during a comparison, and do not edit a script while it runs.

| Changed code | `bench/abcompare.sh` arguments | Wall |
|---|---|---|
| Scan workers, `DirWorkQueue` (`scanner.cpp` scan path) | `-n 40 -c 0-7 -m '^scan$' $base/scandirs build/scandirs /usr 8` | 7 s |
| `Scanner::propagate` | `-n 20 $base/graphbench build/graphbench --only propagate` | 27 s |
| `DirEntry`, `DirEntryStore`, `NameStore` | `-n 10 $base/graphbench build/graphbench --only cold,walk`, plus the `fileindex` row if the file list reads the changed fields | 48 s (+44 s) |
| `packedtreemap.*` | `-n 5 $base/graphbench build/graphbench --only packed` | 83 s |
| `headertreemap.*` | `-n 10 $base/graphbench build/graphbench --only header` | 33 s |
| `flamegraph.*` | `-n 20 $base/graphbench build/graphbench --only flame` | 28 s |
| `treemapcommon.h` | the `packedtreemap` and `headertreemap` rows | 116 s |
| `filelist/fileindex.*` | `-n 10 -c 0-7 $base/filelistbench build/filelistbench --only index --checks on` | 44 s |
| Filter and match (`filequery.*`, `filematch.*`, runner filter path) | `-n 5 -c 0-7 $base/filelistbench build/filelistbench --only filter --checks on --reps 3` | 59 s |
| Sort (`sortFileRows`, `filesortkeys.h`) | `-n 3 -c 0-7 $base/filelistbench build/filelistbench --only sort --checks on --no-std-sort --reps 3` | 85 s |
| Ranking, strip (`filestrip.*`, `rankMatches` paths) | `-n 10 -c 0-7 $base/filelistbench build/filelistbench --rank --only filter --checks on --reps 3 --query a --query .iso --query qx` | 94 s |
| Cancel checks | the row of the code that holds the check, with `--checks both`; plus one `timeout 60 build/filelistbench --only latency` (13 s), compared by eye | |
| `src/ui/` | no benchmark; if the change alters how a graph is built, use that graph's row | |

Limits: multithreaded rows with `--rank` and `selectStrip` reach ~5 % only marginally. Full suites
(`filelistbench` without `--only`: 80 s per launch) and the `-n 20` ranking run (~3 min) are for when a human asks.

## Current behavior to know

- `DirEntry` is 64 bytes (enforced by a `static_assert` in [src/core/direntry.h](src/core/direntry.h)) and `EntryType` includes `MountPoint`
- `EntryRef` is a packed u32 (`pageId << 15 | index`); `allocatedSize` drives layout, sort and the size column; `apparentSize` is display-only (directory totals use `apparentContribution()`)
- Benchmarks: `bench/graphbench.sh` (real-code graph builds; `bench/bench.result.txt` holds recorded results)
- Default scans stay on one filesystem; skipped mount points show `mnt`
- Mount points can be scanned later via **Continue Scanning at Mount Point**
- `Scanner` supports subtree continuation with `continueScan()`, `commitContinueScan()`, and `revertContinueScan()`
- Analysis view is vertical: directory list on top, graph on bottom

## Style

- camelCase for identifiers
- class members use trailing `_`
- struct fields do not use trailing `_`
- keep `src/core` free of Qt
- prefer low-allocation / arena-friendly changes
