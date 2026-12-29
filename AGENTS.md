# AGENTS.md

Short repository notes for coding agents. For current behavior, prefer code over prose when they disagree.

- **Build**: `scripts/build.sh` (or `cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build`)
- **Stack**: C++20, CMake, Ninja, Qt6 Widgets UI, stdlib-only core, pthread scanner threads
- **Targets**: `ldirstat_core`, `ldirstat_ui`, `LDirStat`, `scandirs`, `scanmounts`, `gentree`

## Git

- AI agents may create branches and commits only for temporary research work (prototypes and experiments).
- Only a human stages, commits, and pushes permanent code changes.
- For permanent changes, agents edit only the working tree. Leave staging, committing, and pushing to the human.

## Documentation

- For development lifecycle (DLC) work, start with the [documentation index](docs/README.md). Follow the relevant task, feature and decision links. Work from the request and available evidence when a page is missing.
- Use agreed requirements and accepted decisions for intent. Report discrepancies with the code or target build. Distinguish proposals and open questions from agreed behavior.
- Save DLC documents only on request. Use the indexed paths and the skill's bundled convention. Edit the index only when explicitly requested.
- DLC documents belong in Git alongside the code. Keep `docs/research/` private and out of Git.
- Check related DLC pages together with the writing skill's `scripts/check_documentation.py`. Review any links or metadata the checker flags for manual inspection.

## Structure

- `scripts/`: helper scripts (`build.sh`, `format.sh`, `tidy.sh`, `cppcheck.sh`)
- `src/core/`: core logic without Qt (scanner, filesystem info, flamegraph and treemap layout, arena stores)
- `src/core/dedup/`: duplicate file finder (candidate collection, staged hashing, optional byte comparison). Only `filehash.cpp` includes the vendored xxHash.
- `src/core/filelist/`: File List search (file index, query parsing, filter and sort runner, match classes, best-match strip)
- `src/core/savedscan/`: saved scan files (ncdu-compatible JSON writer and streaming reader, gzip members, tree builder for loaded scans). Only `gzip.cpp` includes `zlib.h`.
- `src/ui/`: UI components (`MainWindow`, builder, directory column browser, graph widgets, scan progress, welcome screen)
- `src/ui/dedup/`: duplicate files UI (window, tree model, detachable search thread, size field)
- `src/ui/filelist/`: File List UI (window, hub, table model, row map, snapshot, highlight delegate)
- `src/app/`: application entry point
- `bench/`: small benchmark tools

## Tooling

- Check formatting across `src/`, `tests/`, and `bench/`: `scripts/format.sh --check`
- Run clang-tidy on `src/`: `scripts/tidy.sh`
- Run cppcheck on `src/`: `scripts/cppcheck.sh`

## Verification

Run these commands from the repository root. Use `scripts/build.sh` to configure the Release build with tests.

- **Format and build**: after a logical batch of C++ edits, run `clang-format -i` on the edited C++ files. Then run `cmake --build build`.
- **Tests**: before you return a C++ change, run `ctest --test-dir build --output-on-failure --no-tests=error`. Run Debug CTest only when the user requests it.
- **cppcheck**:
  - For a `src/` change, run `scripts/cppcheck.sh`.
  - If you edit any C++ file in `tests/` or `bench/`, run `scripts/cppcheck.sh --all` once. This includes test-only and benchmark-only edits.
  - Keep the CMake option `ENABLE_CPPCHECK` off when you run these checks.
- **clang-tidy**:
  - For changed `src/` implementation files, run `clang-tidy -p build --config-file=.clang-tidy --quiet` with their paths.
  - For a narrowly included header, pass a `.cpp` file that includes it. Do this even for a header-only edit.
  - For a widely included header or a change to `.clang-tidy`, run `run-clang-tidy -p build -quiet -j 16 -config-file=.clang-tidy 'src/.*\.cpp$'`.
- **Diagnostics**: report any diagnostic that your change introduces, including diagnostics at unchanged call sites. If the source of a diagnostic is unclear, compare that diagnostic with the baseline for the same check.

### Sanitizers

Run the applicable sanitizer checks in separate build directories.

**Threads, work queues, or cancel tickets**: run the targeted TSan checks below. Run the full TSan suite only when the user requests it.

```sh
set -e
cmake -B build-tsan -G Ninja -DBUILD_TESTING=ON -DLDIRSTAT_SANITIZE=thread && cmake --build build-tsan
ctest --test-dir build-tsan --output-on-failure --no-tests=error -R '^(scanner_tests|dirworkqueue_tests|dedup_tests|savedscan_tests)$'
./build-tsan/filelist_tests -tc='cancellation*'
```

**Arena stores, raw buffers, or index math**: run ASan and UBSan together.

```sh
set -e
cmake -B build-asan -G Ninja -DBUILD_TESTING=ON -DLDIRSTAT_SANITIZE=address,undefined && cmake --build build-asan
ctest --test-dir build-asan --output-on-failure --no-tests=error -j16 -E '^filelist_tests$'
```

If the memory change touches `src/core/filelist/`, also run the matching cases from that build. For example, run `./build-asan/filelist_tests -tc='sort*'` for a sorting change.

### Benchmarks

- **Skip**: skip benchmarks when a change has no plausible effect on core performance. The correctness and static checks above still apply.
- **Quick (default)**: run only the [affected Release commands](bench/baselines/README.md#quick-checks) against the saved reference. If a UI change affects graph construction, run the matching graph command. Aim for 15 seconds per component and 60 seconds total, excluding builds. You do not need a baseline build. [Repeat or investigate](bench/baselines/README.md#interpreting-results) slowdowns of 10% or more.
- **Full**: for optimization work, suspected regressions, or explicit requests, run the targeted [before/after comparisons](docs/agent-tooling.md#recommended-commands-per-code-area). Allow up to 120 seconds per comparison, excluding builds.

## Current behavior to know

- `DirEntry` is 64 bytes. A `static_assert` in [src/core/direntry.h](src/core/direntry.h) enforces this size.
- `EntryType` includes `MountPoint`.
- `EntryRef` is a packed `u32` (`pageId << 15 | index`).
- `allocatedSize` drives layout, sorting, and the size column.
- `apparentSize` is only for output shown to the user. Directory totals use `apparentContribution()`.
- See [bench/baselines/](bench/baselines/README.md) for performance references and machine configuration.
- Default scans stay on one filesystem. Skipped mount points show `mnt`.
- Users can scan skipped mount points later with **Continue Scanning at Mount Point**.
- `Scanner` supports subtree continuation with `continueScan()`, `commitContinueScan()`, and `revertContinueScan()`.
- The analysis view is vertical: the directory list is on top, and the graph is on the bottom.

## Style

- Use `camelCase` for identifiers.
- End class member names with `_`.
- Do not end struct field names with `_`.
- Keep Qt out of `src/core`.
- Prefer low-allocation, arena-friendly changes.
