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
