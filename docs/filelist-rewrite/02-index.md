# Stage 2 · Shared preorder index

## Contract for both roles

Replace `fileindex.h/.cpp`. Use the approved query and match files, `direntry.h`, `direntrystore.h`, `namestore.h`, `cancelticket.h`, UI hub/model and the supplied index and directory-sort declarations. In the private build include `filesort.h` for `detail::sortDirsByName`. Its existing implementation supplies the name order until stage 6. Recompile all consumers with the new index class.

- `FileIndex::build(entries, names, scanRoot, generation, cancel)` returns unique ownership or null for a sentinel, non-directory root or observed cancellation. Preserve generation, immutable accessors, const spans `fileRefs()` and `dirRows()`, counts and ref lookups. The hub shares a const index across windows after completion.
- Directory and MountPoint are directories. File, Symlink and Other each occupy a row. Directory 0 is the supplied root with parent `kNoDir`. For directory d, [d,dirEnd) contains its subtree, [fileBegin,directFileEnd) its direct files and [fileBegin,fileEnd) all its files. Direct ends are nondecreasing and equal the next file begin. `fileBeginOf(dirCount())` returns file count. `rowsUnder` returns the file range for Files, descendants excluding d for Directories, empty for an out-of-range root.
- `dirIndexOf` returns an optional index in logarithmic time. `dirOfFile` finds the first direct end strictly past a valid row in logarithmic time, including runs of empty directories. `dirRank` is tree order with siblings sorted by folded name then increasing directory index. Parent before descendants. The root ranks zero.
- Keep four bytes per file and 24 per `DirRow` plus an eight-byte lookup and four-byte rank per directory. Report object and vector capacities via `memoryBytes()`. No cached names or per-file parent table.

## Implementer brief

Make the construction phases visible on the builder or index. Traverse child links iteratively in sibling order. On entry append all direct non-directories before descending into child directories. Close both subtree ranges on exit. Use counts as bounded reserve hints, allowing unpropagated totals and extra nonregular files. Avoid dangling stack or row references when vectors grow.

Build a compact ref-to-index lookup using packed 32-bit halves and two stable 16-bit counting passes on the ref. For ranks, call the synchronous single-thread directory sort with stores, const directory span, empty output vector and ticket. It returns success and indices 1 through D−1 in folded name order, ties by index. Group stably by parent in linear space. A first child follows its parent and each sibling advances by the preceding subtree's directory count. Release temporary storage between phases. Poll entry and final return, descent and unwind, long sibling lists, lookup and rank work. No recursion proportional to tree depth.

Use `NameStore*`, `index*`, `sort: Folder*` and `cancellation*` in `tests/filelist_tests.cpp`. RepoTree has six directories, eleven rows, four under docs and an empty mount. FolderTree ranks in input order must be `[0,3,4,5,1,2]`. Check nested builds restart at zero, folded ties and tail bytes beyond eight, and stale or mid-rank cancellation returns null. Extend coverage with a mount holding children, interleaved direct files, underestimated counts and consecutive empty directories at the end. Include exact ref/range round trips and the end sentinel.

**Submit** the index pair and tests, a directory/range/rank table, memory and cancellation results, and the gate results below.

## Reviewer brief

Trace the file under `a/b` in FolderTree through insertion, subtree closure, inverse parent lookup and rank assignment. Explain why `a/b` precedes `a-c` in folder order even though their storage order differs. Inspect stack growth, direct-end equality, size accounting, scratch release and cancellation while unwinding a deep chain. Confirm the directory sort needs no finished rank table.

Run **Release and analysis** with wide tidy, **Memory** with `cases='NameStore*,index*,sort: Folder*,cancellation*'`, **Threads**, **Index** and **Latency** (polling). Supplement with the Folder comparison from **Extra keys** for parent lookup. Inspect deep-chain and wide-root samples and the index memory line.

**Human decision evidence** includes the traced ranges and ranks, nested and mount fixtures, exact memory accounting, full checks, timing and cancellation distributions. Return any changed row identity, extra resident table or unbounded traversal.
