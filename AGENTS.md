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

- Check formatting across `src/`, `tests/`, and `bench/` with `scripts/format.sh --check`.
- clang-tidy `src/`: `scripts/tidy.sh`
- cppcheck `src/`: `scripts/cppcheck.sh`

## Verification

Run these commands from the repository root. Use `scripts/build.sh` to configure the Release build with tests.

- After a logical batch of C++ edits, run `clang-format -i` with the paths of the C++ files you edited,
  then `cmake --build build`.
- Before handing back a C++ change, run `ctest --test-dir build --output-on-failure --no-tests=error`.
  Run Debug CTest only when requested.
- For a `src/` change, run `scripts/cppcheck.sh`. If any C++ file under `tests/` or `bench/` changed,
  use `scripts/cppcheck.sh --all` once, including for test-only and benchmark-only edits.
  Leave the CMake option `ENABLE_CPPCHECK` off when running these checks.
- For changed `src/` implementation files, run `clang-tidy -p build --config-file=.clang-tidy --quiet`
  with their paths. For a narrowly included header, pass a `.cpp` that includes it, even for a header-only edit.
  For a widely included header or a change to `.clang-tidy`, run
  `run-clang-tidy -p build -quiet -j 16 -config-file=.clang-tidy 'src/.*\.cpp$'`.
- Report diagnostics introduced by your change, including those emitted at unchanged call sites.
  If attribution is unclear, compare the individual diagnostic with the baseline for the same check.

Run the applicable sanitizer checks in separate build directories.

**Threads, work queues, or cancel tickets** — run the targeted TSan checks below. Run the full TSan suite only when requested.

```sh
set -e
cmake -B build-tsan -G Ninja -DBUILD_TESTING=ON -DLDIRSTAT_SANITIZE=thread && cmake --build build-tsan
ctest --test-dir build-tsan --output-on-failure --no-tests=error -R '^(scanner_tests|dirworkqueue_tests)$'
./build-tsan/filelist_tests -tc='cancellation*'
```

**Arena stores, raw buffers, or index math** — run ASan and UBSan together.

```sh
set -e
cmake -B build-asan -G Ninja -DBUILD_TESTING=ON -DLDIRSTAT_SANITIZE=address,undefined && cmake --build build-asan
ctest --test-dir build-asan --output-on-failure --no-tests=error -j16 -E '^filelist_tests$'
```

If the memory change touches `src/core/filelist/`, also run the matching cases from that build,
for example `./build-asan/filelist_tests -tc='sort*'` for a sorting change.

### Benchmarks

- **Skip** benchmarking when a change has no plausible impact on core performance. The correctness
  and static checks above still apply.
- **Quick (default)**. Run only the [affected Release commands](bench/baselines/README.md#quick-checks)
  against the saved reference, including the relevant graph for UI changes that alter graph construction.
  Aim for 15 seconds per component and 60 seconds total, excluding builds. No baseline build is needed.
  [Repeat or investigate](bench/baselines/README.md#interpreting-results) slowdowns of 10% or more.
- **Full**. For optimization work, suspected regressions or explicit requests, use the targeted
  [before/after comparisons](docs/agent-tooling.md#recommended-commands-per-code-area).
  Allow up to 120 seconds per comparison, excluding builds.

## Current behavior to know

- `DirEntry` is 64 bytes (enforced by a `static_assert` in [src/core/direntry.h](src/core/direntry.h)) and `EntryType` includes `MountPoint`
- `EntryRef` is a packed u32 (`pageId << 15 | index`); `allocatedSize` drives layout, sort and the size column; `apparentSize` is display-only (directory totals use `apparentContribution()`)
- Performance references and machine configuration live in [bench/baselines/](bench/baselines/README.md).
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
